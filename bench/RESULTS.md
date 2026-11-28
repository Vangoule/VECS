# VECS benchmark results

**Setup:** MSVC 19.51 (VS 2026), `/O2 /std:c++20 /EHsc /DNDEBUG`, x64, Windows 11, 24 hardware threads. Figures are medians of repeated runs, in nanoseconds per entity or per component operation.

## Core operations: `bench/benchmark.cpp`
Components: `Position` and `Velocity`, each three floats. `bench/benchmark_legacy.cpp` runs the same workloads against the initial version of the library (commit `2ac4119`), so the two can be compared. That version is capped at `MAX_ENTITIES = 10000`, which is why the comparison uses N = 10,000.

| Workload (N = 10,000) | `2ac4119` | current | speed-up |
|---|---:|---:|---:|
| create universe + entities (single run) | 40.51 | 25.39 | 1.6x |
| attach 2 components (deferred + tick) | 115.75 | 21.43 | 5.4x |
| detach 2 components (deferred + tick) | 128.44 | 18.12 | 7.1x |
| `eachComponent<Position>` (x += 1) | 148.32 | 0.24 | 618x |
| `eachEntity<Position, Velocity>` (p += v) | 28.66 | 1.43 | 20.0x |
| random `get<Position>` | 12.24 | 2.46 | 5.0x |
| `hasComponent<Position, Velocity>` | 17.81 | 4.35 | 4.1x |
| `eachEntity<Position, Velocity>` after fragmenting Velocity | 47.63 | 2.11 | 22.6x |
| `alignComponents<Position, Velocity>` (one pass) | n/a | 4.60 | |
| `eachEntity<Position, Velocity>` after realigning | n/a | 1.44 | |

In `2ac4119`, `eachComponent` iterated a copy of the storage, so its writes were lost. The benchmark's "writes persist" probe checks for this.

### N = 1,000,000

| Workload | ns/op |
|---|---:|
| `eachComponent<Position>` | 0.26 |
| `eachEntity<Position, Velocity>` aligned | 1.65 |
| `eachEntity<Position, Velocity>` fragmented | 10.46 |
| `alignComponents` (one pass) | 13.46 |
| `eachEntity<Position, Velocity>` realigned | 1.67 |
| attach / detach 2 components (deferred) | 22.45 / 18.91 |
| random `get<Position>` | 19.18 |

Iteration runs at memory-bandwidth speed because each component type is one packed array. Fragmentation only costs anything once the data stops fitting in cache. `alignComponents` costs about one fragmented pass and brings iteration back to sequential speed.

### Memory (N = 10,000; working-set delta / private-bytes delta)

| | `2ac4119` | current |
|---|---:|---:|
| ECS + universe + entities | 260 KB / 256 KB | 536 KB / 316 KB (includes the thread pool's 23 worker threads) |
| Position + Velocity on every entity | 4,924 KB / 4,552 KB | 1,480 KB / 1,664 KB (peak, incl. 20k queued requests) |
| ...after `Universe::shrinkToFit()` | n/a | 676 KB / 636 KB |
| each additional component type holding 1 component | 235 KB | 1.0 KB measured, 4.2 KB exact |
| total | 7,064 KB | 1,220 KB / 952 KB |

- **`2ac4119`:** every component type permanently reserves `MAX_ENTITIES` slots. Each slot is 24 bytes, because the virtual destructor adds an 8-byte vptr and padding to a 12-byte component. That gives 234 KB per type even when the type is unused. On top of that come two `unordered_map`s with one node per component.
- **Current:** each storage is a packed, 64-byte-aligned array (12 B per component) plus 8 B per component for the owning entity, plus 4 KB sparse pages allocated only for the entity-index ranges that are used. Entities cost 12 B each. `ComponentManager::memoryUsage()` and `Universe::debugReport()` report exact figures.
- Deferred-request buffers keep their peak capacity, so steady-state ticks never allocate. After a one-off burst such as a level load, call `Universe::shrinkToFit()` to give the memory back.
- Pass `ECSConfig{ .workerThreads = 0 }` to run without worker threads.

## Features: `bench/features_benchmark.cpp`
1,000,000 entities, `/arch:AVX2`, median of 15 runs.

### Joins: `eachEntity<Position, const Velocity>` (p += v * dt)
| Layout | ns/op |
|---|---:|
| storages filled in the same order | 1.91 |
| fragmented (random attach order) | 11.95 |
| grouped (`group<Position, Velocity>()`; building the group once takes 20.6 ms) | 0.90 |

### SIMD over the group (same work)
| Variant | ns/op |
|---|---:|
| `eachEntity`, grouped | 0.90 |
| `eachChunk` + flat float loop (auto-vectorised) | 0.46 |
| `eachChunk` + AVX2 intrinsics | 0.56 |
| `parallelEachChunk` + AVX2 | 0.17 |

The kernel is memory bound, so hand-written intrinsics are no faster than the auto-vectorised loop.

### Parallel iteration
| Workload | serial | parallel | speed-up |
|---|---:|---:|---:|
| memory bound (p += v * dt) | 0.86 | 0.23 | 3.7x (limited by memory bandwidth) |
| compute bound (64 sqrt per entity) | 250.3 | 13.7 | 18.3x |

### Deferred requests
| Operation | ns/op |
|---|---:|
| `attachComponent` queued from one thread | 13.4 |
| `attachComponent` queued from `parallelEachEntity` | 3.1 |
| `tick()` applying the queued attaches | 10.0 |

Inside parallel sections each thread queues into its own buffer, so requests from many threads don't contend on a lock.

### Other
| Operation | ns/op |
|---|---:|
| `createEntities` (bulk) | 4.4 |
| `attachComponents` / `attachComponentsWith` (bulk) | 15.8 / 11.7 |
| `createEntity` + `emplaceComponent` loop, for comparison | 18.6 |
| join with `exclude<Mass>` (25% excluded) | 1.32 |
| detach + attach, grouped type | 39.2 |
| detach + attach, ungrouped type | 13.2 |
| `saveSnapshot` (55.9 MB) | 6.5 |
| `loadSnapshot` (validate + apply) | 11.5 |

Grouped types pay for keeping the group packed on every attach and detach; iteration over the group is where that pays back.

## Reproducing

```bat
:: core operations
cl /O2 /std:c++20 /EHsc /DNDEBUG /I include /I bench bench\benchmark.cpp src\vecs\core\*.cpp psapi.lib
benchmark.exe            :: N = 10000, 50 reps
benchmark.exe 1000000 20 :: N = 1M, 20 reps

:: features
cl /O2 /arch:AVX2 /std:c++20 /EHsc /DNDEBUG /I include /I bench bench\features_benchmark.cpp src\vecs\core\*.cpp psapi.lib
features_benchmark.exe 1000000 15

:: initial version, for comparison
git archive 2ac4119 | tar -x -C ..\vecs_baseline
cl /O2 /std:c++20 /EHsc /DNDEBUG /I ..\vecs_baseline\include /I bench bench\benchmark_legacy.cpp ..\vecs_baseline\src\vecs\core\*.cpp psapi.lib
```

With CMake on Windows: `-DVECS_BUILD_BENCHMARKS=ON` builds `vecs_benchmark` and `vecs_features_benchmark`.
