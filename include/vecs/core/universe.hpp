#pragma once
#include "../component/component_manager.hpp"
#include "../component/runtime_component.hpp"
#include "../entity/entity_manager.hpp"
#include "../system/system_access.hpp"
#include "action_queue.hpp"
#include "event_manager.hpp"
#include "events.hpp"
#include "resources.hpp"
#include "snapshot.hpp"
#include "sync.hpp"
#include "thread_pool.hpp"
#include "type_id.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <concepts>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace VECS
{
	/*How a Universe behaves when it runs out of reserved memory.*/
	enum class GrowthPolicy
	{
		/*Containers grow on demand (reservations are a performance hint). The default.*/
		Grow,
		/*Nothing grows past what was reserved: exceeding a capacity fails instead of allocating.
		  createEntity returns NULL_ENTITY, attaches return a null handle / false, the overflow counter
		  is incremented and (if assertOnOverflow) an assertion fires. Component types must be reserved
		  with reserveComponents before they can be attached.*/
		Fixed,
	};

	/*Memory to preallocate. Within these numbers, gameplay never allocates.*/
	struct Capacity
	{
		uint32_t entities = 0; /*live entities (and distinct entity indices)*/
		uint32_t actions = 0;  /*deferred requests queued between ticks, per component type and for destroys/defer*/
	};

	struct UniverseConfig
	{
		Capacity reserve{};
		GrowthPolicy growth = GrowthPolicy::Grow;
		bool assertOnOverflow = true; /*only used with GrowthPolicy::Fixed*/
	};

	namespace detail
	{
		/*Plans and runs a join over the storages of Cs (each `T` or `const T`), skipping entities that have
		  any of Xs. Slots [0, prefix) are known to line up in every storage (single type, or an owning group),
		  so they are read directly with no lookups; the rest are probed.*/
		template<typename Excluded, typename... Cs>
		struct Join;

		template<typename... Xs, typename... Cs>
		struct Join<Exclude<Xs...>, Cs...>
		{
			std::tuple<ComponentStorage<std::remove_const_t<Cs>>*...> storages;
			std::tuple<const ComponentStorage<Xs>*...> excluded;
			const SparseSet* driver = nullptr;
			uint32_t prefix = 0; /*slots that line up in every storage*/
			uint32_t count = 0;  /*driver slots to visit*/
			bool exact = false;  /*every visited slot lines up (chunk iteration possible)*/

			explicit Join(ComponentManager& manager)
				: storages{ manager.findStorage<std::remove_const_t<Cs>>()... }, excluded{ manager.findStorage<Xs>()... }
			{
				const SparseSet* sets[] = { static_cast<const SparseSet*>(std::get<ComponentStorage<std::remove_const_t<Cs>>*>(storages))... };
				for (const SparseSet* s : sets)
					if (!s)
						return;

				driver = sets[0];
				for (const SparseSet* s : sets)
					if (s->size() < driver->size())
						driver = s;

				if constexpr (sizeof...(Cs) == 1)
				{
					prefix = count = driver->size();
					exact = true;
				}
				else
				{
					const Group* group = sets[0]->group();
					const bool allOwned = group && std::all_of(std::begin(sets), std::end(sets), [&](const SparseSet* s) { return s->group() == group; });
					if (allOwned)
					{
						prefix = group->size();
						exact = group->owned().size() == sizeof...(Cs);
					}
					count = exact ? prefix : driver->size();
				}
			}

			bool valid() const { return driver != nullptr; }

			bool isExcluded(Entity ent) const
			{
				(void)ent;
				return std::apply([&](const auto*... x) { return ((x && x->contains(ent)) || ... || false); }, excluded);
			}

			template<typename Function>
			void run(Function& func, uint32_t begin, uint32_t end) const
			{
				runImpl(func, begin, end, std::index_sequence_for<Cs...>{});
			}

			template<typename Function, size_t... I>
			void runImpl(Function& func, uint32_t begin, uint32_t end, std::index_sequence<I...>) const
			{
				const Entity* entities = driver->entities().data();
				const uint32_t aligned = std::min(end, prefix);
				for (uint32_t i = begin; i < aligned; ++i)
				{
					if constexpr (sizeof...(Xs) > 0)
						if (isExcluded(entities[i]))
							continue;
					invoke(func, entities[i], ((void)I, i)...);
				}
				for (uint32_t i = std::max(begin, aligned); i < end; ++i)
				{
					const Entity ent = entities[i];
					if constexpr (sizeof...(Xs) > 0)
						if (isExcluded(ent))
							continue;
					const uint32_t slots[] = { std::get<I>(storages)->slotOf(ent, i)... };
					if (((slots[I] == SparseSet::NPOS) || ...))
						continue;
					invoke(func, ent, slots[I]...);
				}
			}

			template<typename Function, typename... Slots>
			void invoke(Function& func, Entity ent, Slots... slots) const
			{
				invokeImpl(func, ent, std::index_sequence_for<Cs...>{}, slots...);
			}

			template<typename Function, size_t... I, typename... Slots>
			void invokeImpl(Function& func, Entity ent, std::index_sequence<I...>, Slots... slots) const
			{
				if constexpr (std::invocable<Function&, Entity, Cs&...>)
				{
					func(ent, static_cast<Cs&>(std::get<I>(storages)->atSlot(slots))...);
				}
				else
				{
					(void)ent;
					func(static_cast<Cs&>(std::get<I>(storages)->atSlot(slots))...);
				}
			}

			/*func(span<const Entity>, span<Cs>...) for slots [begin, end); only valid when exact.*/
			template<typename Function>
			void chunk(Function& func, uint32_t begin, uint32_t end) const
			{
				std::apply([&](auto*... s) {
					func(std::span<const Entity>(driver->entities().data() + begin, end - begin),
						std::span<Cs>(s->components().data() + begin, end - begin)...);
				}, storages);
			}

		};
	}

	/*A world of entities and their components.

	  Immediate vs deferred:
	    createEntity(ies), emplaceComponent, attachComponentNow, attachComponents, detachComponentNow,
	    destroyEntityNow apply immediately. Main thread only, and not inside a query over the affected type.
	    attachComponent, detachComponent, destroyEntity, defer are queued and applied on the next tick().
	    They are thread-safe: call them from query callbacks, parallel systems and parallelEach* workers.
	    tick() applies queued requests in this order: component attaches/detaches (per type, in request
	    order), then defer()ed actions, then entity destruction.

	  Threading: one thread at a time may make immediate (structural) changes. Queries, getComponent and
	  getResource may run concurrently as long as no two threads write the same component; the
	  SystemManager guarantees this using each system's declareAccess. Debug builds assert when an
	  immediate change is attempted inside a parallel section.

	  Memory: by default every container grows on demand. Call reserve() / reserveComponents() (or pass
	  UniverseConfig::reserve) during loading to preallocate; within the reserved capacity no operation
	  allocates. GrowthPolicy::Fixed turns the reservation into a hard limit.*/
	VECS_DLL_WARNINGS_PUSH
	class VECS_API Universe
	{
	public:
		explicit Universe(EventManager& eventManager, const UniverseConfig& config = {});
		~Universe() = default;
		Universe(const Universe&) = delete;
		Universe& operator=(const Universe&) = delete;

		/*Applies all deferred requests. Main thread, outside any parallel section.*/
		void tick();

		/*Worker threads used by parallelEach*. Without one (the default for a standalone Universe) the
		  parallel functions run on the calling thread. ECS sets its own pool.*/
		void setThreadPool(ThreadPool* pool) { m_threadPool = pool; }
		ThreadPool* getThreadPool() const { return m_threadPool; }

		/*While alive, immediate structural changes assert (debug). Used around parallel work.*/
		class ParallelScope
		{
		public:
			explicit ParallelScope(Universe& universe) : m_universe(universe) { m_universe.m_parallelDepth.fetch_add(1, std::memory_order_relaxed); }
			~ParallelScope()
			{
				/*Leaving the outermost section: merge per-thread request shards (all workers are done).*/
				if (m_universe.m_parallelDepth.fetch_sub(1, std::memory_order_acq_rel) == 1)
					m_universe.m_componentManager.flushShards();
			}
			ParallelScope(const ParallelScope&) = delete;
			ParallelScope& operator=(const ParallelScope&) = delete;

		private:
			Universe& m_universe;
		};

		bool inParallelSection() const { return m_parallelDepth.load(std::memory_order_relaxed) != 0; }

		/* ---------------- Entities ---------------- */

		Entity createEntity();

		/*Creates out.size() entities into `out`, returns how many were created (fewer only if a Fixed
		  capacity was reached). EntityCreated is only built and emitted when something listens.*/
		uint32_t createEntities(std::span<Entity> out);

		/*Queues the entity for destruction, returns false if it is not alive. Thread-safe.*/
		bool destroyEntity(Entity ent);

		/*Emits EntityRemoved, detaches all components (emitting ComponentDetached) and frees the ID.*/
		bool destroyEntityNow(Entity ent);

		bool isValidEntity(Entity ent) const { return m_entityManager.isAlive(ent); }

		uint32_t getNumEntities() const { return m_entityManager.getNumEntities(); }

		/* ---------------- Components ---------------- */

		/*Queues attaching a component (stored by value in the type's own request buffer, no type erasure),
		  returns false if the entity is not alive or (Fixed) the request buffer is full. Thread-safe.
		  The attach is skipped if the entity is destroyed (or already has the component) by the time
		  the queue is processed.*/
		template<isComponentType ComponentType>
		bool attachComponent(Entity ent, ComponentType comp);

		/*Attaches immediately, returns a handle or a null handle if the entity is dead or already has one.*/
		template<isComponentType ComponentType>
		ComponentHandle<ComponentType> attachComponentNow(Entity ent, ComponentType comp);

		/*Constructs a component in place immediately: emplaceComponent<Position>(ent, 1.0f, 2.0f, 3.0f).*/
		template<isComponentType ComponentType, typename... Args>
		ComponentHandle<ComponentType> emplaceComponent(Entity ent, Args&&... args);

		/*Attaches a copy of `value` to every entity in the span, immediately. Storage grows at most once.
		  Returns how many were attached (dead entities and entities that already have one are skipped).*/
		template<isComponentType ComponentType>
		uint32_t attachComponents(std::span<const Entity> entities, const ComponentType& value);

		/*Like attachComponents, but each component is made by make(Entity) -> ComponentType.*/
		template<isComponentType ComponentType, typename Function>
			requires std::invocable<Function&, Entity>
		uint32_t attachComponentsWith(std::span<const Entity> entities, Function&& make);

		/*Queues detaching a component, returns false if the entity is not alive. Thread-safe.*/
		template<isComponentType ComponentType>
		bool detachComponent(Entity ent);

		template<isComponentType ComponentType>
		bool detachComponentNow(Entity ent);

		/*True if the entity has every listed component.*/
		template<isComponentType... ComponentTypes>
			requires (sizeof...(ComponentTypes) > 0)
		bool hasComponent(Entity ent) const;

		/*Direct pointer to the component, or nullptr. Use getComponent<const T> for read-only access.
		  Invalidated by attaches/detaches of the same type.*/
		template<isQueryType ComponentType>
		ComponentType* getComponent(Entity ent);

		/*Safe long-lived handle to the component (null if absent).*/
		template<isComponentType ComponentType>
		ComponentHandle<ComponentType> getHandle(Entity ent);

		/*Creates the storages of these types now. Needed before loading a snapshot into a fresh universe,
		  and to make deferred attaches from worker threads use the typed buffer from the first frame.*/
		template<isComponentType... ComponentTypes>
		void registerComponents();

		/*Queues func(Universe&) (or func()) to run on the main thread during the next tick(). Thread-safe.*/
		template<typename Function>
		bool defer(Function&& func);

		/* ---------------- Run-time component types and raw access ----------------
		  See runtime_component.hpp. Every function takes a type ID: a run-time type's ID, or typeHash<T> for a
		  C++ type whose storage exists. Same rules as the typed API: *Now functions are immediate (main thread,
		  not inside a query over the type), the others are deferred and thread-safe. */

		/*Registers a run-time component type and creates its storage. Returns its ID, or 0 if the description
		  is invalid or the ID is already used by a different type. Registering an identical type again is
		  allowed and returns the same ID. Types stay registered for the universe's lifetime.*/
		uint64_t registerRuntimeComponent(const RuntimeComponentDesc& desc);

		/*Every run-time type registered in this universe, in registration order.*/
		std::vector<RuntimeComponentType> getRuntimeComponents() const;

		/*Layout of a type with a storage, or a null info.*/
		ComponentTypeInfo getComponentTypeInfo(uint64_t typeId) const;

		/*Attaches a copy of `data` (componentSize bytes; nullptr = the type's default value) immediately.
		  Returns the stored component, or nullptr if the entity is dead, already has one or the type is unknown.*/
		void* attachComponentRawNow(Entity ent, uint64_t typeId, const void* data = nullptr);

		/*Queues the attach (data is copied now). Returns false if the entity is dead, the type is unknown or
		  (Fixed) the request buffer is full. Thread-safe.*/
		bool attachComponentRaw(Entity ent, uint64_t typeId, const void* data = nullptr);

		bool detachComponentRawNow(Entity ent, uint64_t typeId);

		/*Queues the detach. Thread-safe.*/
		bool detachComponentRaw(Entity ent, uint64_t typeId);

		bool hasComponentRaw(Entity ent, uint64_t typeId) const;

		/*Pointer to the entity's component or nullptr. getComponentRaw is read-write (checked as writes(typeId)
		  in systems), readComponentRaw read-only.*/
		void* getComponentRaw(Entity ent, uint64_t typeId);
		const void* readComponentRaw(Entity ent, uint64_t typeId);

		/*reserveComponents for a type known by ID. Returns false if the type has no storage.*/
		bool reserveComponentsRaw(uint64_t typeId, uint32_t count);

		/*group<Ts...>() for types known by ID (every type needs a storage). Returns nullptr on conflict.*/
		Group* groupRaw(std::span<const uint64_t> typeIds);

		/*Calls func(context, chunk) for every batch of entities matching the query (see RawChunk). Batches hold at
		  most `chunkSize` entities (0 = 256, or the whole range when contiguous). Works for any combination of
		  types: it is fastest (contiguous columns, no lookups) for a single type or an owning group of exactly
		  the queried types. Returns false (and calls nothing) if the query names no types or too many.
		  Structural changes inside func must use the deferred API.*/
		bool eachChunkRaw(const RawQuery& query, RawChunkFunction func, void* context, uint32_t chunkSize = 0);

		/*Same with any callable taking (const RawChunk&).*/
		template<typename Function>
			requires std::invocable<Function&, const RawChunk&>
		bool eachChunkRaw(const RawQuery& query, Function&& func, uint32_t chunkSize = 0)
		{
			using Fn = std::remove_reference_t<Function>;
			return eachChunkRaw(query, [](void* context, const RawChunk& chunk) { (*static_cast<Fn*>(context))(chunk); },
				static_cast<void*>(std::addressof(func)), chunkSize);
		}

		/*Calls func(Entity, void* const* components) per matching entity; components[c] is query.components[c].*/
		template<typename Function>
			requires std::invocable<Function&, Entity, void* const*>
		bool eachEntityRaw(const RawQuery& query, Function&& func)
		{
			return eachChunkRaw(query, [&func](const RawChunk& chunk) {
				void* components[MAX_RAW_QUERY_COMPONENTS];
				for (uint32_t i = 0; i < chunk.count; ++i)
				{
					for (uint32_t c = 0; c < chunk.columnCount; ++c)
						components[c] = chunk.component(c, i);
					func(chunk.entities[i], static_cast<void* const*>(components));
				}
			});
		}

		/* ---------------- Groups ---------------- */

		/*Creates (or returns) an owning group: entities with all of ComponentTypes are kept packed at the front
		  of each storage in the same order, so eachEntity / eachChunk / parallelEachEntity over exactly these
		  types read parallel arrays with no lookups, as fast as iterating one type. A type can belong to one
		  group. Costs a few slot swaps per grouped attach/detach. Returns nullptr on conflict.*/
		template<isComponentType... ComponentTypes>
		Group* group();

		/* ---------------- Resources ---------------- */

		/*Global singletons (time, input, config...) stored by type. getResource<const T> for read-only access.*/
		template<typename T, typename... Args>
		T& setResource(Args&&... args) { return m_resources.set<T>(std::forward<Args>(args)...); }

		template<typename T>
		T* getResource()
		{
			detail::checkAccess<T>();
			return m_resources.get<std::remove_const_t<T>>();
		}

		template<typename T>
		bool hasResource() const { return m_resources.has<std::remove_const_t<T>>(); }

		template<typename T>
		bool removeResource() { return m_resources.remove<T>(); }

		/*Resources by key, for types known only at run time (described by a script, read through
		  reflection). getResourceRaw finds typed ones too, under their typeHash.*/
		void* setResourceRaw(uint64_t key, size_t size, size_t alignment, const void* initial, std::string_view name)
		{
			return m_resources.setRaw(key, size, alignment, initial, name);
		}
		void* getResourceRaw(uint64_t key) { return m_resources.getRaw(key); }
		const void* getResourceRaw(uint64_t key) const { return m_resources.getRaw(key); }
		bool removeResourceRaw(uint64_t key) { return m_resources.removeRaw(key); }

		/* ---------------- Memory ---------------- */

		/*Preallocates entity tables (and the sparse pages of every reserved component type) for
		  `capacity.entities` entities, and every deferred-request buffer for `capacity.actions` requests.
		  Only ever grows capacity. With GrowthPolicy::Fixed this also raises the hard limits.*/
		void reserve(Capacity capacity);

		/*Preallocates storage for `count` components of a type, plus sparse pages for every reserved entity
		  index (4 bytes per entity index), so attaching never allocates while within capacity.
		  With GrowthPolicy::Fixed a type must be reserved before it can be attached, and `count` is its limit.*/
		template<isComponentType ComponentType>
		void reserveComponents(uint32_t count);

		void reserveEntities(uint32_t count) { reserve({ .entities = count }); }

		/*Releases spare capacity held by component storages and queues (e.g. after a level load).
		  Does nothing with GrowthPolicy::Fixed, which keeps its reservation for its whole lifetime.*/
		void shrinkToFit();

		/*Heap bytes held by entities, components, queues and resources (approximate).*/
		size_t memoryUsage() const;

		/*Deferred requests waiting for the next tick.*/
		size_t pendingCount() const;

		const UniverseConfig& getConfig() const { return m_config; }

		/*Number of operations rejected because a Fixed capacity was exceeded.*/
		uint32_t getOverflowCount() const { return m_overflowCount.load(std::memory_order_relaxed); }

		/*Component reservations made so far, used to recreate an identical universe (ECS::resetUniverse).*/
		struct ComponentReservation
		{
			uint64_t typeId;
			uint32_t count;
			void (*apply)(Universe&, uint32_t); /*nullptr = reserveComponentsRaw(typeId, count)*/
		};
		const std::vector<ComponentReservation>& getComponentReservations() const { return m_componentReservations; }
		void applyReservations(const std::vector<ComponentReservation>& reservations);

		/*Human-readable summary of entities, every component type, queues and memory, for logs/overlays.*/
		std::string debugReport() const;

		/* ---------------- Iteration ----------------
		  Query types are `T` (read-write) or `const T` (read-only, callbacks get const T&).
		  Callbacks are f(Cs&...) or f(Entity, Cs&...). Pass VECS::exclude<Xs...> first to skip entities that
		  have any of Xs. Use only the deferred API for structural changes inside callbacks. */

		/*Entities that have every listed component.*/
		template<isQueryType... ComponentTypes, typename... Excluded>
			requires (sizeof...(ComponentTypes) > 0)
		std::vector<Entity> entitiesWith(Exclude<Excluded...> = {});

		/*Fastest iteration: a linear walk over the packed component array.*/
		template<isQueryType ComponentType, typename Function>
		void eachComponent(Function&& func);

		/*Calls func for every entity that has all listed components. With an owning group over exactly these
		  types it is a linear walk; otherwise it walks the smallest storage and probes the others at the same
		  dense slot first, falling back to an O(1) lookup.*/
		template<isQueryType... ComponentTypes, typename Function>
			requires (sizeof...(ComponentTypes) > 0) && (!std::is_same_v<std::remove_cvref_t<Function>, Exclude<>>)
		void eachEntity(Function&& func);

		template<isQueryType... ComponentTypes, typename... Excluded, typename Function>
			requires (sizeof...(ComponentTypes) > 0)
		void eachEntity(Exclude<Excluded...>, Function&& func);

		/*SIMD-friendly iteration: func(span<const Entity>, span<Cs>...) over contiguous, 64-byte aligned
		  arrays where element i of every span belongs to the same entity. Available for a single type or an
		  owning group of exactly these types; returns false (and calls nothing) otherwise.
		  `chunkSize` splits the range (0 = one chunk). Chunks start on a multiple of chunkSize, so with a
		  multiple of 16 every chunk start stays cache-line aligned for small components.*/
		template<isQueryType... ComponentTypes, typename Function>
			requires (sizeof...(ComponentTypes) > 0)
		bool eachChunk(Function&& func, uint32_t chunkSize = 0);

		/*Parallel versions: the range is split into blocks of `grain` items run on the thread pool.
		  func is called concurrently and must be thread-safe (only touch the components it is given, use
		  atomics/thread-local state for anything else, and the deferred API for structural changes).*/
		template<isQueryType ComponentType, typename Function>
		void parallelEachComponent(Function&& func, uint32_t grain = 4096);

		template<isQueryType... ComponentTypes, typename Function>
			requires (sizeof...(ComponentTypes) > 0) && (!std::is_same_v<std::remove_cvref_t<Function>, Exclude<>>)
		void parallelEachEntity(Function&& func, uint32_t grain = 4096);

		template<isQueryType... ComponentTypes, typename... Excluded, typename Function>
			requires (sizeof...(ComponentTypes) > 0)
		void parallelEachEntity(Exclude<Excluded...>, Function&& func, uint32_t grain = 4096);

		/*Chunks processed in parallel, chunk size `grain`. Returns false like eachChunk.*/
		template<isQueryType... ComponentTypes, typename Function>
			requires (sizeof...(ComponentTypes) > 0)
		bool parallelEachChunk(Function&& func, uint32_t grain = 4096);

		/*Reorders the storages of Others so entities shared with Lead are laid out in Lead's order, making
		  eachEntity<Lead, Others...> a purely sequential walk again after attach/detach churn has shuffled
		  the storages. O(number of Lead components); call it occasionally, not every tick. Grouped storages
		  are already ordered and are skipped. Pointers into the reordered storages are invalidated.*/
		template<isComponentType Lead, isComponentType... Others>
		void alignComponents();

		/*Calls func(Entity) for every live entity.*/
		template<typename Function>
			requires std::invocable<Function&, Entity>
		void run(Function&& func);

		/* ---------------- Snapshots ----------------
		  A memory image of every entity, component and trivially copyable resource, for save games,
		  rollback netcode and undo. Components must be trivially copyable. Requests must be applied first
		  (no pending deferred requests). Loading emits no events. Every component type in the snapshot must
		  already have a storage in this universe (registerComponents) and every resource must exist; with
		  GrowthPolicy::Fixed the snapshot must fit in the reservation. Loading is all-or-nothing: the
		  snapshot is fully validated before anything is changed. */
		bool saveSnapshot(Snapshot& snapshot) const;

		/*A 64-bit hash of the whole state: the entity table (generations and free indices), every
		  component storage in type-ID order with entities in index order, and every trivially copyable
		  resource in type order. It doesn't depend on storage layout or insertion history, so two worlds
		  with the same contents hash the same, and a snapshot round trip keeps the hash. Component and
		  resource bytes are hashed as stored, padding included: keep simulation types free of padding,
		  or zero it, for the hash to be meaningful. Empty (tag) types count by membership only. No pending requests may be queued.*/
		uint64_t hashState() const;
		bool loadSnapshot(const Snapshot& snapshot);

		ComponentManager* getComponentManager() { return &m_componentManager; }
		EntityManager* getEntityManager() { return &m_entityManager; }
		EventManager* getEventManager() { return &m_eventManager; }
		ResourceStore* getResources() { return &m_resources; }

	private:
		template<isQueryType... ComponentTypes, typename... Excluded, typename Function>
		void eachEntityImpl(Exclude<Excluded...>, Function& func);

		template<isQueryType... ComponentTypes, typename... Excluded, typename Function>
		void parallelEachEntityImpl(Exclude<Excluded...>, Function& func, uint32_t grain);

		template<isQueryType... ComponentTypes, typename Function>
		bool chunkImpl(Function& func, uint32_t chunkSize, bool parallel);

		template<isQueryType... ComponentTypes>
		static void checkQueryAccess() { (detail::checkAccess<ComponentTypes>(), ...); }

		template<typename Function>
		void parallelFor(uint32_t count, uint32_t grain, Function&& func)
		{
			if (m_threadPool)
				m_threadPool->parallelFor(count, grain, std::forward<Function>(func));
			else if (count > 0 && detail::insideRequestChunk())
				func(0u, count);
			else if (count > 0)
			{
				grain = grain == 0 ? 1 : grain;
				ThreadPool::runInline(count, grain, (count + grain - 1) / grain, detail::forkRequests(), func);
			}
		}

		bool isFixed() const { return m_config.growth == GrowthPolicy::Fixed; }
		void reportOverflow(const char* what);
		static void overflowThunk(void* universe, const char* what) { static_cast<Universe*>(universe)->reportOverflow(what); }

		void assertImmediateAllowed() const
		{
			VECS_ASSERT(!inParallelSection(),
				"Immediate structural change inside a parallel section; use the deferred API (attachComponent, destroyEntity, defer)");
		}

		/*Queues a generic deferred action, enforcing the Fixed policy (queue capacity, inline-only storage).*/
		template<typename Function>
		bool enqueue(Function&& func);

		EventManager& m_eventManager;
		UniverseConfig m_config;
		std::atomic<uint32_t> m_overflowCount{ 0 };
		std::atomic<uint32_t> m_parallelDepth{ 0 };
		ThreadPool* m_threadPool = nullptr;
		EntityManager m_entityManager;
		ComponentManager m_componentManager;
		ActionQueue m_actionQueue;
		std::vector<std::pair<RequestKey, Entity>> m_destroyQueue;
		std::vector<std::pair<RequestKey, Entity>> m_destroySortScratch;
		mutable SpinLock m_destroyLock;
		ResourceStore m_resources;
		std::vector<ComponentReservation> m_componentReservations;
	};
	VECS_DLL_WARNINGS_POP

	VECS_DLL_WARNINGS_PUSH
	/*eachChunkRaw as a loop the caller drives: each next() fills `chunk` with the following batch, so
	  iteration can be paused between batches and resumed (an enumerator in another language, a
	  coroutine). The queried storages count as iterated for the iterator's whole life, so immediate
	  attaches and detaches of those types assert until it is destroyed; use the deferred API. A
	  chunk's pointers stay valid until the next call to next() or the iterator's destruction.
	  Not copyable or movable: chunks point into it.*/
	class VECS_API RawQueryIterator
	{
	public:
		/*chunkSize as eachChunkRaw's.*/
		RawQueryIterator(Universe& universe, const RawQuery& query, uint32_t chunkSize = 0);
		~RawQueryIterator();
		RawQueryIterator(const RawQueryIterator&) = delete;
		RawQueryIterator& operator=(const RawQueryIterator&) = delete;

		/*False when the query names no types or too many (eachChunkRaw's false).*/
		bool isValid() const { return m_valid; }
		/*The next batch, or false when there are no more.*/
		bool next(RawChunk& chunk);

	private:
		static constexpr uint32_t INLINE_CHUNK = 256;
		static constexpr uint32_t INLINE_COLUMNS = 8;

		bool m_valid = false;
		bool m_contiguous = false;
		uint32_t m_columnCount = 0;
		uint32_t m_excludedCount = 0;
		uint32_t m_step = 0;
		/*Contiguous: the next batch's first index. Gather: the next driver entity to look at.*/
		uint32_t m_position = 0;
		uint32_t m_count = 0;
		const SparseSet* m_driver = nullptr;
		SparseSet* m_sets[MAX_RAW_QUERY_COMPONENTS] = {};
		const SparseSet* m_excluded[MAX_RAW_QUERY_COMPONENTS] = {};
		uint32_t m_strides[MAX_RAW_QUERY_COMPONENTS] = {};
		void* m_columns[MAX_RAW_QUERY_COMPONENTS] = {};
		uint32_t* m_slotColumns[MAX_RAW_QUERY_COMPONENTS] = {};
		/*A gathered batch whose slots are consecutive in every column: where each column's run starts.*/
		void* m_runColumns[MAX_RAW_QUERY_COMPONENTS] = {};
		std::optional<SparseSet::IterationGuard> m_guards[MAX_RAW_QUERY_COMPONENTS];
		Entity* m_gathered = nullptr;
		Entity m_inlineEntities[INLINE_CHUNK];
		uint32_t m_inlineSlots[INLINE_COLUMNS * INLINE_CHUNK];
		std::vector<Entity> m_heapEntities;
		std::vector<uint32_t> m_heapSlots;
	};
	VECS_DLL_WARNINGS_POP

	/* ======================== Implementation ======================== */

	template<isComponentType ComponentType>
	inline bool Universe::attachComponent(Entity ent, ComponentType comp)
	{
		if (!isValidEntity(ent))
			return false;
		auto* storage = m_componentManager.findStorage<ComponentType>();
		if (!storage)
		{
			if (isFixed())
			{
				reportOverflow("VECS: component type was not reserved with reserveComponents (GrowthPolicy::Fixed)");
				return false;
			}
			if (inParallelSection())
			{
				/*Creating a storage is not thread-safe; let the main thread create it during tick.*/
				return enqueue([ent, comp = std::move(comp)](Universe& u) mutable {
					u.m_componentManager.getComponentStorage<ComponentType>().queueAttach(ent, std::move(comp), false);
				});
			}
			storage = &m_componentManager.getComponentStorage<ComponentType>();
			storage->reservePending(m_config.reserve.actions);
		}
		if (inParallelSection() && !isFixed())
		{
			storage->queueAttachSharded(ent, std::move(comp));
			return true;
		}
		if (!storage->queueAttach(ent, std::move(comp), isFixed()))
		{
			reportOverflow("VECS: deferred request buffer is at its reserved capacity (GrowthPolicy::Fixed)");
			return false;
		}
		return true;
	}

	template<isComponentType ComponentType>
	inline ComponentHandle<ComponentType> Universe::attachComponentNow(Entity ent, ComponentType comp)
	{
		return emplaceComponent<ComponentType>(ent, std::move(comp));
	}

	template<isComponentType ComponentType, typename... Args>
	inline ComponentHandle<ComponentType> Universe::emplaceComponent(Entity ent, Args&&... args)
	{
		assertImmediateAllowed();
		if (!isValidEntity(ent))
			return {};
		if (isFixed())
		{
			auto* storage = m_componentManager.findStorage<ComponentType>();
			if (!storage)
			{
				reportOverflow("VECS: component type was not reserved with reserveComponents (GrowthPolicy::Fixed)");
				return {};
			}
			if (storage->contains(ent))
				return {};
			if (!storage->canEmplaceWithoutAllocating(ent))
			{
				reportOverflow("VECS: component storage is at its reserved capacity (GrowthPolicy::Fixed)");
				return {};
			}
		}
		return m_componentManager.emplaceComponent<ComponentType>(ent, std::forward<Args>(args)...);
	}

	template<isComponentType ComponentType, typename Function>
		requires std::invocable<Function&, Entity>
	inline uint32_t Universe::attachComponentsWith(std::span<const Entity> entities, Function&& make)
	{
		assertImmediateAllowed();
		ComponentStorage<ComponentType>* storage = isFixed()
			? m_componentManager.findStorage<ComponentType>()
			: &m_componentManager.getComponentStorage<ComponentType>();
		if (!storage)
		{
			reportOverflow("VECS: component type was not reserved with reserveComponents (GrowthPolicy::Fixed)");
			return 0;
		}
		if (!isFixed())
		{
			const size_t needed = storage->size() + entities.size();
			if (needed > storage->capacity())
				storage->reserve(std::max(needed, storage->capacity() * 2));
		}

		uint32_t attached = 0;
		for (const Entity ent : entities)
		{
			if (!isValidEntity(ent) || storage->contains(ent))
				continue;
			if (isFixed() && !storage->canEmplaceWithoutAllocating(ent))
			{
				reportOverflow("VECS: component storage is at its reserved capacity (GrowthPolicy::Fixed)");
				break;
			}
			if (m_componentManager.emplaceComponent<ComponentType>(ent, make(ent)))
				++attached;
		}
		return attached;
	}

	template<isComponentType ComponentType>
	inline uint32_t Universe::attachComponents(std::span<const Entity> entities, const ComponentType& value)
	{
		return attachComponentsWith<ComponentType>(entities, [&value](Entity) -> const ComponentType& { return value; });
	}

	template<isComponentType ComponentType>
	inline bool Universe::detachComponent(Entity ent)
	{
		if (!isValidEntity(ent))
			return false;
		auto* storage = m_componentManager.findStorage<ComponentType>();
		if (!storage)
			return true; /*nothing of this type exists, so there is nothing to detach*/
		if (inParallelSection() && !isFixed())
		{
			storage->queueDetachSharded(ent);
			return true;
		}
		if (!storage->queueDetach(ent, isFixed()))
		{
			reportOverflow("VECS: deferred request buffer is at its reserved capacity (GrowthPolicy::Fixed)");
			return false;
		}
		return true;
	}

	template<isComponentType ComponentType>
	inline bool Universe::detachComponentNow(Entity ent)
	{
		assertImmediateAllowed();
		return isValidEntity(ent) && m_componentManager.detachComponent<ComponentType>(ent);
	}

	template<isComponentType... ComponentTypes>
		requires (sizeof...(ComponentTypes) > 0)
	inline bool Universe::hasComponent(Entity ent) const
	{
		return (m_componentManager.hasComponent<ComponentTypes>(ent) && ...);
	}

	template<isQueryType ComponentType>
	inline ComponentType* Universe::getComponent(Entity ent)
	{
		detail::checkAccess<ComponentType>();
		return m_componentManager.getComponent<std::remove_const_t<ComponentType>>(ent);
	}

	template<isComponentType ComponentType>
	inline ComponentHandle<ComponentType> Universe::getHandle(Entity ent)
	{
		return m_componentManager.getHandleFromEntity<ComponentType>(ent);
	}

	template<isComponentType... ComponentTypes>
	inline void Universe::registerComponents()
	{
		assertImmediateAllowed();
		auto one = [this](SparseSet& storage) { storage.reservePending(m_config.reserve.actions); };
		(one(m_componentManager.getComponentStorage<ComponentTypes>()), ...);
	}

	template<typename Function>
	inline bool Universe::defer(Function&& func)
	{
		using Fn = std::decay_t<Function>;
		if constexpr (std::invocable<Fn&, Universe&>)
		{
			return enqueue([this, f = Fn(std::forward<Function>(func))]() mutable { f(*this); });
		}
		else
		{
			static_assert(std::invocable<Fn&>, "defer expects func(Universe&) or func()");
			return enqueue(std::forward<Function>(func));
		}
	}

	template<typename Function>
	inline bool Universe::enqueue(Function&& func)
	{
		using Fn = std::decay_t<Function>;
		if constexpr (std::invocable<Fn&, Universe&>)
		{
			return enqueue([this, f = Fn(std::forward<Function>(func))]() mutable { f(*this); });
		}
		else
		{
			if (isFixed())
			{
				if constexpr (!Action::storesInline<Fn>)
				{
					reportOverflow("VECS: deferred action too large to store without allocating; raise VECS_ACTION_INLINE_SIZE "
						"or use the immediate API (GrowthPolicy::Fixed)");
					return false;
				}
				else
				{
					Action action(std::forward<Function>(func));
					if (!m_actionQueue.tryAddWithoutAllocating(action))
					{
						reportOverflow("VECS: deferred action queue is at its reserved capacity (GrowthPolicy::Fixed)");
						return false;
					}
					return true;
				}
			}
			m_actionQueue.add(Action(std::forward<Function>(func)));
			return true;
		}
	}

	template<isComponentType... ComponentTypes>
	inline Group* Universe::group()
	{
		assertImmediateAllowed();
		return m_componentManager.group<ComponentTypes...>();
	}

	template<isQueryType... ComponentTypes, typename... Excluded>
		requires (sizeof...(ComponentTypes) > 0)
	inline std::vector<Entity> Universe::entitiesWith(Exclude<Excluded...> excluded)
	{
		std::vector<Entity> entities;
		eachEntity<ComponentTypes...>(excluded, [&](Entity ent, ComponentTypes&...) { entities.push_back(ent); });
		return entities;
	}

	template<isQueryType ComponentType, typename Function>
	inline void Universe::eachComponent(Function&& func)
	{
		static_assert(std::invocable<Function&, ComponentType&> || std::invocable<Function&, Entity, ComponentType&>,
			"eachComponent callback must be callable as f(ComponentType&) or f(Entity, ComponentType&)");
		eachEntityImpl<ComponentType>(Exclude<>{}, func);
	}

	template<isQueryType... ComponentTypes, typename Function>
		requires (sizeof...(ComponentTypes) > 0) && (!std::is_same_v<std::remove_cvref_t<Function>, Exclude<>>)
	inline void Universe::eachEntity(Function&& func)
	{
		eachEntity<ComponentTypes...>(Exclude<>{}, std::forward<Function>(func));
	}

	template<isQueryType... ComponentTypes, typename... Excluded, typename Function>
		requires (sizeof...(ComponentTypes) > 0)
	inline void Universe::eachEntity(Exclude<Excluded...>, Function&& func)
	{
		static_assert(detail::areUnique<std::remove_const_t<ComponentTypes>...>, "eachEntity component types must be unique");
		static_assert(std::invocable<Function&, Entity, ComponentTypes&...> || std::invocable<Function&, ComponentTypes&...>,
			"eachEntity callback must be callable as f(ComponentTypes&...) or f(Entity, ComponentTypes&...)");
		eachEntityImpl<ComponentTypes...>(Exclude<Excluded...>{}, func);
	}

	template<isQueryType... ComponentTypes, typename... Excluded, typename Function>
	inline void Universe::eachEntityImpl(Exclude<Excluded...>, Function& func)
	{
		checkQueryAccess<ComponentTypes...>();
		detail::Join<Exclude<Excluded...>, ComponentTypes...> join(m_componentManager);
		if (!join.valid())
			return;
		std::apply([&](auto*... s) {
			SparseSet::IterationGuard guards[] = { SparseSet::IterationGuard(*s)... };
			(void)guards;
			join.run(func, 0, join.count);
		}, join.storages);
	}

	template<isQueryType... ComponentTypes, typename Function>
		requires (sizeof...(ComponentTypes) > 0)
	inline bool Universe::eachChunk(Function&& func, uint32_t chunkSize)
	{
		return chunkImpl<ComponentTypes...>(func, chunkSize, false);
	}

	template<isQueryType... ComponentTypes, typename Function>
		requires (sizeof...(ComponentTypes) > 0)
	inline bool Universe::parallelEachChunk(Function&& func, uint32_t grain)
	{
		return chunkImpl<ComponentTypes...>(func, grain, true);
	}

	template<isQueryType... ComponentTypes, typename Function>
	inline bool Universe::chunkImpl(Function& func, uint32_t chunkSize, bool parallel)
	{
		static_assert(detail::areUnique<std::remove_const_t<ComponentTypes>...>, "eachChunk component types must be unique");
		static_assert(std::invocable<Function&, std::span<const Entity>, std::span<ComponentTypes>...>,
			"eachChunk callback must be callable as f(std::span<const Entity>, std::span<ComponentTypes>...)");
		checkQueryAccess<ComponentTypes...>();

		detail::Join<Exclude<>, ComponentTypes...> join(m_componentManager);
		if constexpr (sizeof...(ComponentTypes) > 1)
		{
			if (!join.valid() || !join.exact)
				return false; /*no owning group of exactly these types*/
		}
		if (!join.valid())
			return true; /*nothing of this type exists: zero chunks*/
		if (join.count == 0)
			return true;

		const uint32_t step = chunkSize == 0 ? join.count : chunkSize;
		auto runRange = [&](uint32_t begin, uint32_t end) {
			for (uint32_t b = begin; b < end; b += step)
				join.chunk(func, b, std::min(b + step, end));
		};

		std::apply([&](auto*... s) {
			SparseSet::IterationGuard guards[] = { SparseSet::IterationGuard(*s)... };
			(void)guards;
			if (parallel)
			{
				ParallelScope scope(*this);
				/*Each parallelFor block is a whole number of chunks, so chunk boundaries do not depend on the thread count.*/
				const uint32_t chunks = (join.count + step - 1) / step;
				parallelFor(chunks, 1, [&](uint32_t first, uint32_t last) {
					runRange(first * step, std::min(last * step, join.count));
				});
			}
			else
			{
				runRange(0, join.count);
			}
		}, join.storages);
		return true;
	}

	template<isQueryType ComponentType, typename Function>
	inline void Universe::parallelEachComponent(Function&& func, uint32_t grain)
	{
		static_assert(std::invocable<Function&, ComponentType&> || std::invocable<Function&, Entity, ComponentType&>,
			"parallelEachComponent callback must be callable as f(ComponentType&) or f(Entity, ComponentType&)");
		parallelEachEntityImpl<ComponentType>(Exclude<>{}, func, grain);
	}

	template<isQueryType... ComponentTypes, typename Function>
		requires (sizeof...(ComponentTypes) > 0) && (!std::is_same_v<std::remove_cvref_t<Function>, Exclude<>>)
	inline void Universe::parallelEachEntity(Function&& func, uint32_t grain)
	{
		parallelEachEntity<ComponentTypes...>(Exclude<>{}, std::forward<Function>(func), grain);
	}

	template<isQueryType... ComponentTypes, typename... Excluded, typename Function>
		requires (sizeof...(ComponentTypes) > 0)
	inline void Universe::parallelEachEntity(Exclude<Excluded...>, Function&& func, uint32_t grain)
	{
		static_assert(detail::areUnique<std::remove_const_t<ComponentTypes>...>, "parallelEachEntity component types must be unique");
		static_assert(std::invocable<Function&, Entity, ComponentTypes&...> || std::invocable<Function&, ComponentTypes&...>,
			"parallelEachEntity callback must be callable as f(ComponentTypes&...) or f(Entity, ComponentTypes&...)");
		parallelEachEntityImpl<ComponentTypes...>(Exclude<Excluded...>{}, func, grain);
	}

	template<isQueryType... ComponentTypes, typename... Excluded, typename Function>
	inline void Universe::parallelEachEntityImpl(Exclude<Excluded...>, Function& func, uint32_t grain)
	{
		checkQueryAccess<ComponentTypes...>();
		detail::Join<Exclude<Excluded...>, ComponentTypes...> join(m_componentManager);
		if (!join.valid())
			return;
		std::apply([&](auto*... s) {
			SparseSet::IterationGuard guards[] = { SparseSet::IterationGuard(*s)... };
			(void)guards;
			ParallelScope scope(*this);
			parallelFor(join.count, grain, [&](uint32_t begin, uint32_t end) { join.run(func, begin, end); });
		}, join.storages);
	}

	template<isComponentType ComponentType>
	inline void Universe::reserveComponents(uint32_t count)
	{
		assertImmediateAllowed();
		auto& storage = m_componentManager.getComponentStorage<ComponentType>();
		storage.reserve(count);
		const uint32_t indexCount = m_config.reserve.entities > 0 ? m_config.reserve.entities : count;
		storage.reservePages(indexCount);
		storage.reservePending(m_config.reserve.actions);

		constexpr uint64_t id = typeHash<ComponentType>;
		for (auto& r : m_componentReservations)
		{
			if (r.typeId == id)
			{
				r.count = std::max(r.count, count);
				return;
			}
		}
		m_componentReservations.push_back({ id, count, [](Universe& u, uint32_t n) { u.reserveComponents<ComponentType>(n); } });
	}

	template<isComponentType Lead, isComponentType... Others>
	inline void Universe::alignComponents()
	{
		assertImmediateAllowed();
		const auto* lead = m_componentManager.findStorage<Lead>();
		if (!lead)
			return;
		auto alignOne = [lead](SparseSet* other) { if (other) other->alignTo(*lead); };
		(alignOne(m_componentManager.findStorage<Others>()), ...);
	}

	template<typename Function>
		requires std::invocable<Function&, Entity>
	inline void Universe::run(Function&& func)
	{
		/*Entities created inside func are not visited; use destroyEntity (deferred) rather than
		  destroyEntityNow inside func, otherwise entities may be skipped.*/
		const uint32_t count = m_entityManager.getNumEntities();
		for (uint32_t i = 0; i < count && i < m_entityManager.getNumEntities(); ++i)
			func(m_entityManager.aliveAt(i));
	}
}
