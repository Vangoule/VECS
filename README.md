# VECS
Vangoule's Entity Component System. An ECS using modern C++20 features: components of each type are stored contiguously, the interface is easy to use, and type safety is enforced through concepts and typed storage.

## Design
- **Components** are plain structs deriving from the empty tag `VECS::Component` (no vtable, so no size overhead). Each type is stored packed in its own sparse set, in a 64-byte-aligned array, so iterating one type is a linear walk over contiguous memory.
- **Entities** are `{index, generation}` handles. Destroying an entity bumps the generation, so stale handles are detected instead of aliasing a recycled entity. Generations start at 1, so generation 0 is null: a zero-filled `Entity` (in a zero-initialised component, or one written from another language) is `NULL_ENTITY`, never entity 0.
- **Structural changes** (`attachComponent`, `detachComponent`, `destroyEntity`, `defer`) are deferred to the next `tick()`. They are safe to request while iterating and from any thread. `...Now` / `emplaceComponent` variants apply immediately.
- **Type IDs** are 64-bit hashes of the type name, computed at compile time. They are the same in every DLL or shared library, so a universe can be shared across module boundaries.
- **Events** are dispatched synchronously and typed. `subscribe()` returns an RAII `Subscription`; `addEventListener()` returns a stable `ListenerId`. `queueEvent()` is thread-safe and delivers on the main thread during the next `ECS::tick`.

## Usage
```cpp
#include <vecs/vecs.hpp>

struct Position : VECS::Component { float x = 0, y = 0, z = 0; };
struct Velocity : VECS::Component { float x = 0, y = 0, z = 0; };
struct Frozen   : VECS::Component {};

struct MoveSystem : VECS::System
{
	// Optional: lets the scheduler run this alongside systems that don't touch Position.
	void declareAccess(VECS::SystemAccess& access) override { access.writes<Position>().reads<Velocity>(); }

	void tick(float dt) override
	{
		m_universe->eachEntity<Position, const Velocity>(VECS::exclude<Frozen>, [dt](Position& p, const Velocity& v) {
			p.x += v.x * dt; p.y += v.y * dt; p.z += v.z * dt;
		});
	}
};

int main()
{
	VECS::ECS ecs;                                     // a thread pool sized to the machine
	VECS::Universe* universe = ecs.createUniverse();
	ecs.getSystemManager()->addSystemWith<MoveSystem>({ .priority = 0, .phase = VECS::UpdatePhase::Fixed });

	VECS::Entity e = universe->createEntity();
	universe->attachComponent(e, Position{});          // deferred
	universe->emplaceComponent<Velocity>(e, 1.0f, 0.0f, 0.0f); // immediate

	auto sub = ecs.getEventManager()->subscribe<VECS::Events::EntityRemoved>([](const VECS::Events::EntityRemoved& removed) {
		(void)removed; // react to removed.entity
	});

	for (int frame = 0; frame < 3; ++frame)
		ecs.tick(1.0f / 60.0f);                        // or ecs.tick() to measure dt automatically
}
```

### Queries
- `eachComponent<T>(f)`: one type, the fastest loop.
- `eachEntity<A, B, ...>(f)`: entities that have all of the listed types. The callback is `f(A&, B&...)` or `f(Entity, A&, B&...)`.
- `const T` gives read-only access: the callback gets `const T&`, and the scheduler can run readers in parallel.
- `VECS::exclude<X, Y>` as the first argument skips entities that have any of the excluded types.
- `entitiesWith<...>()` collects the matching entities; `getComponent<const T>(e)` is a read-only lookup.
- To keep a reference across frames, use `ComponentHandle<T>` (`universe->getHandle<T>(e)`). It becomes null once the component is gone. Debug builds assert if a handle is used after its universe was destroyed.

### Groups
```cpp
universe->group<Position, Velocity>();   // once, e.g. after loading
```
A group keeps every entity that has all of its types at the front of each of those storages, at the same index in each. Queries over exactly those types become a linear walk over parallel arrays, with no lookups. A type can belong to one group, and grouped attaches and detaches cost a few extra swaps. For ungrouped types, `alignComponents<Lead, Others...>()` restores a sequential layout after heavy churn.

### SIMD
`eachChunk` hands out contiguous, aligned spans in which element `i` of every span belongs to the same entity. It works for a single type or an owning group of exactly the listed types, and returns `false` otherwise:
```cpp
universe->eachChunk<Position, const Velocity>([dt](std::span<const VECS::Entity>, std::span<Position> p, std::span<const Velocity> v) {
	float* pf = &p.data()->x; const float* vf = &v.data()->x;   // {x,y,z}[n] is just 3n floats
	for (size_t i = 0; i < p.size() * 3; ++i) pf[i] += vf[i] * dt; // auto-vectorised, or use intrinsics
});
```
Components stay array-of-structs, so `T&` access keeps working everywhere. Chunks give the SIMD-friendly view where you want it.

### Threading
- `parallelEachComponent`, `parallelEachEntity` and `parallelEachChunk` split the work across the ECS thread pool (`ECSConfig::workerThreads`), or through an optional external `VECS::ParallelExecutor` (`ECSConfig::executor`) so an engine can run VECS on its own job system without VECS spawning worker threads or depending on that library. The callback runs concurrently, so it should only touch the components it is given, plus atomics or deferred requests.
- **Deferred API is thread-safe.** `attachComponent`, `detachComponent`, `destroyEntity`, `defer` and `EventManager::queueEvent` can be called from worker threads. Inside parallel sections each thread writes to its own request shard, so there is no contention.
- **Deterministic request order.** `tick()` applies requests in program order, as if every `parallelFor` chunk and every system in a parallel batch had run one after another: system by schedule position, then chunk by index, then call order. So the result never depends on the thread count or on which worker ran what. Requests made outside systems come after them, in each thread's call order (deterministic when made from one thread, normally the main one). Nested parallel work inside a chunk runs inline.
- **Immediate (structural) changes are single-threaded.** In debug builds, `createEntity`, `emplaceComponent`, `...Now`, `group`, `reserve` and `tick` assert if called inside a parallel section.
- **Systems** run in priority order within their phase. Consecutive systems whose `declareAccess` declarations don't conflict run at the same time:
  - Two systems conflict if one writes a type the other reads or writes.
  - A system that declares nothing is *exclusive*: it runs alone on the main thread and may do anything. Code that never declares access therefore behaves like a plain sequential loop.
  - Debug builds assert when a system queries a type it did not declare.

### Frame structure
`ECS::tick(dt)` runs these steps in order:
1. Apply the deferred requests: per component type in request order, then `defer` actions, then entity destruction.
2. Deliver queued events.
3. Run the `Fixed` phase 0..`maxFixedStepsPerTick` times with `fixedTimestep`, applying requests after each step.
4. Run the `Variable` phase once with `dt`.

Use `getFixedAlpha()` to interpolate rendering between fixed steps.

### Resources, snapshots, diagnostics
```cpp
universe->setResource<GameTime>();                 // one instance per type: time, input, settings...
universe->getResource<const GameTime>()->elapsed;
// A type known only at run time (a script's): plain bytes under a key; snapshots and hashes hold it.
void* fog = universe->setResourceRaw(runtimeTypeId("Script:Fog"), size, alignment, defaults, "Fog");
universe->getResourceRaw(runtimeTypeId("Script:Fog"));   // also finds typed ones under typeHash<T>

VECS::Snapshot snap;
universe->saveSnapshot(snap);                      // memcpy image of entities, components, trivially copyable resources
universe->loadSnapshot(snap);                      // rollback; validated first, all-or-nothing, emits no events
uint64_t h = universe->hashState();                // 64-bit hash of entities, components and trivially copyable resources

std::puts(universe->debugReport().c_str());        // per-type counts, capacities, memory, queues, overflows
```
- Snapshots need trivially copyable components and no pending requests.
- `hashState()` doesn't depend on storage layout or history: equal contents hash equally, and a snapshot round trip keeps the hash. It hashes bytes as stored, so keep simulation types free of padding (tag types count by membership).
- They are only valid for the same build. To load into a fresh universe, `registerComponents<...>()` and create the same groups and resources first.
- Bulk operations: `createEntities(span)`, `attachComponents<T>(span, value)` and `attachComponentsWith<T>(span, make)`.

### Run-time component types and raw access
Components that are not C++ types, such as a scripting language's blittable structs, are described by data and stored like any other component (packed, 64-byte aligned, groups, snapshots):

```cpp
const uint64_t health = universe->registerRuntimeComponent({
	.name = "Managed:Game.Health",            // ID = runtimeTypeId(name) unless .id is given
	.size = 8, .alignment = 4,
	.defaultValue = &defaults,                // optional; otherwise zero-filled
});
void* h = universe->attachComponentRawNow(e, health, &data);   // or attachComponentRaw (deferred, thread-safe)
universe->getComponentRaw(e, health);                           // readComponentRaw for read-only access
universe->detachComponentRawNow(e, health);
```

- Run-time components are plain bytes: VECS copies them with `memcpy` and never constructs or destroys them.
- Attaching and detaching them emits `Events::RuntimeComponentAttached` / `RuntimeComponentDetached` with the type ID.
- Every `*Raw` function also works for C++ types by `typeHash<T>` once their storage exists (`registerComponents<T>()`), and C++ types still emit their typed events. This lets editors and serializers work purely by type ID.
- `getComponentTypeInfo(id)` returns the name, size and alignment of any registered type. `getRuntimeComponents()` lists the run-time ones, and `ECS::resetUniverse()` re-registers them.
- `reserveComponentsRaw(id, n)` and `groupRaw(ids)` are the by-ID versions of `reserveComponents<T>` and `group<Ts...>()`.

Raw queries hand out **batches**, so a foreign-language callback is crossed once per chunk, not once per entity:

```cpp
const uint64_t ids[] = { health, VECS::typeHash<Position> };
universe->eachChunkRaw({ .components = ids, .exclude = {}, .writeMask = 0b01 }, [](const VECS::RawChunk& chunk) {
	for (uint32_t i = 0; i < chunk.count; ++i)
		static_cast<Health*>(chunk.component(0, i))->hp += 1;   // column 0 written, column 1 read-only
});
```

- A raw query works for any combination of types and up to 64 columns.
- For a single type, or an owning group of exactly the queried types (with no exclusions), the columns are `contiguous`, so entity `i` is at `columns[c] + i * strides[c]`. Otherwise each column carries the entities' `slots`, except that a batch (with no exclusions) whose storages hold the same entities at the same slots as the driving one (storages filled in the same order, as when entities get their components together; one `memcmp` each per batch) is handed over `contiguous` too, with nothing gathered. That can change from batch to batch, so test `contiguous` per chunk. `chunk.component(c, i)` handles both cases.
- There is also a non-template overload, `eachChunkRaw(query, void (*)(void*, const RawChunk&), context, chunkSize)`, for C interop. `eachEntityRaw` calls a function once per entity.
- `RawQueryIterator(universe, query, chunkSize)` is the same walk driven by the caller: `next(chunk)` gives one batch at a time, so a query can be paused and resumed (an enumerator in a scripting language). Its storages count as iterated for its whole life, so immediate attaches and detaches of those types assert until it is destroyed; a chunk's pointers last until the next `next()`.
- Systems declare access by ID with `access.reads(id)` / `access.writes(id)`. In debug builds, raw access is checked against that declaration, just like typed access.
- `SparseSet::lookupTable()` hands out a storage's own lookup tables (sparse pages, dense entities, components, stride), so a scripting runtime can find an entity's component without a call per entity: the slot is `pages[index >> PAGE_BITS][index & PAGE_MASK]`, the entity's only when `entities[slot]` equals it. The tables last until the storage next attaches, detaches or reorders. Typed and raw lookups are unchanged by it.

## Strict mode: trivial components only
Components are fastest when they are **trivially copyable**: storage then moves and swaps them with plain memory copies, and they own no heap memory. Constructors and `= 0` initialisers are fine; virtual functions and members like `std::string`, `std::vector` or `std::unique_ptr` are not.

Define `VECS_REQUIRE_TRIVIAL_COMPONENTS` project-wide to turn a non-trivial component into a compile error: `/DVECS_REQUIRE_TRIVIAL_COMPONENTS`, the Visual Studio Preprocessor Definitions, or `-DVECS_REQUIRE_TRIVIAL_COMPONENTS=ON` with CMake. The compiler then reports:

```
error C2672: 'VECS::Universe::attachComponent': no matching overloaded function found
note: the concept 'VECS::isComponentType<Named>' evaluated to false
note: the concept 'VECS::isTrivialComponent<Named>' evaluated to false
```

To keep strict mode on but allow a specific component anyway:

```cpp
struct Label : VECS::Component { std::string text; };
template<> inline constexpr bool VECS::allowNonTrivialComponent<Label> = true;
```

## Preallocation
By default every container grows on demand. To keep gameplay free of allocations, reserve during loading:

```cpp
VECS::Universe* universe = ecs.createUniverse({
	.reserve = { .entities = 10'000, .actions = 10'000 }, // actions = deferred requests between two ticks (per type)
	.growth  = VECS::GrowthPolicy::Grow,                   // or Fixed for a hard budget
});
universe->reserveComponents<Position>(10'000);
universe->reserveComponents<Velocity>(10'000);
```

- **`Grow`** (the default): within the reservation nothing allocates. Going past it still works; the containers just grow.
- **`Fixed`**: the reservation is a hard budget, and nothing allocates after loading.
  - When the budget is exceeded, `createEntity` returns `NULL_ENTITY`, attaches fail, and `getOverflowCount()` goes up. If `assertOnOverflow` is on, there is also an assertion.
  - A component type must be reserved before it can be attached.
  - Deferred attaches are stored by value in the type's own preallocated buffer, so components of any size can be deferred.
  - `defer` actions must fit in `VECS_ACTION_INLINE_SIZE`.
  - Fixed universes use one locked request buffer, not per-thread shards.
- `reserveComponents<T>` also preallocates the sparse lookup pages for every reserved entity index, which costs 4 bytes per entity per type. That is what makes attaching allocation-free.
- `ECS::resetUniverse()` recreates the universe with the same config and component reservations.

You never allocate components yourself with `new`. Pass them by value or construct them in place with `emplaceComponent<T>(e, args...)`; the universe stores them contiguously.

## Configuration macros
Every translation unit must agree on these, so set them in the build, not in a source file.

| Macro | Effect |
|---|---|
| `VECS_ASSERT_HANDLER=fn` | Route assertion failures to `void fn(const char* msg, const char* file, int line)` in every build type. |
| `VECS_ASSERT(c, msg)` | Replace the assertion macro entirely. |
| `VECS_DEBUG_CHECKS=0/1` | Handle-lifetime and system-access checks. Defaults to on when `NDEBUG` is not defined. |
| `VECS_REQUIRE_TRIVIAL_COMPONENTS` | Strict mode (see above). |
| `VECS_ACTION_INLINE_SIZE` | Bytes of inline storage per `defer` action (default 56). |
| `VECS_COMPONENT_ALIGNMENT` | Alignment of component arrays (default 64). |
| `VECS_SHARED` / `VECS_EXPORTS` | Shared-library build (see below). `VECS_API` can also be predefined. |

## Building
- **CMake:**
  ```
  cmake -S . -B build && cmake --build build && ctest --test-dir build
  ```
  - Options: `-DVECS_SANITIZE=address|undefined|thread`, `-DVECS_BUILD_BENCHMARKS=ON` (Windows) and `-DVECS_WARNINGS_AS_ERRORS=ON`.
  - Consume it with `add_subdirectory(VECS)` or FetchContent, or install it and use `find_package(VECS)`. Either way, link `VECS::vecs`.
- **Shared library:** `-DVECS_BUILD_SHARED=ON` builds `vecs` as a DLL / `.so`, and consumers get `VECS_SHARED` automatically. To compile VECS into your own DLL instead (an engine DLL used by game modules), define `VECS_SHARED` everywhere and `VECS_EXPORTS` only for that DLL.
  - All of VECS's per-thread state lives in the library, not in headers: declared-access checks, deferred-request shards and the thread-pool flags. Systems and queries compiled into another module therefore behave exactly like local ones. The `dll_shared_library` test checks this.
  - Build every module with the same compiler and configuration (it is a C++ interface).
  - Storages of C++ types have their vtable in the module that created them, so destroy universes holding a module's types before unloading that module.
- **Visual Studio:** `VECS.sln` contains the library, the tests, the stress test, the strict-mode test and the benchmark. Use the x64 configurations.
- **CI:** `.github/workflows/ci.yml` builds and tests MSVC (Debug, Release, ASan), GCC 13 (Release, ASan+UBSan) and Clang 18 (Release, TSan).

See `tests/tests.cpp` for the full behaviour, `tests/stress_test.cpp` for the randomized model check, and `bench/RESULTS.md` for performance.
