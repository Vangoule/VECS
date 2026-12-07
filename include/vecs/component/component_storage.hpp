#pragma once
#include "vecs/utils/stable_sort.hpp"
#include "../core/config.hpp"
#include "../core/event_manager.hpp"
#include "../core/events.hpp"
#include "../core/request_order.hpp"
#include "../core/snapshot.hpp"
#include "../core/sync.hpp"
#include "../core/type_id.hpp"
#include "../entity/entity.hpp"
#include "component.hpp"
#include "component_handle.hpp"
#include "runtime_component.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace VECS
{
	class ComponentManager;
	class EntityManager;
	class Group;

	namespace detail
	{
		/*Deferred requests made inside a parallel section go to one of these per-thread shards instead of a
		  single locked buffer, so worker threads do not contend. A thread always uses the same shard.*/
		inline constexpr uint32_t REQUEST_SHARDS = 16;

		/*This thread's shard. Defined in the library (not inline) so every module sees the same value.*/
		VECS_API uint32_t threadShard();
	}

	/*How storages behave when applying requests: the Universe's growth policy and its overflow reporter.*/
	struct StoragePolicy
	{
		bool fixed = false;
		void (*overflow)(void* context, const char* what) = nullptr;
		void* context = nullptr;

		void reportOverflow(const char* what) const
		{
			if (overflow)
				overflow(context, what);
		}
	};

	/*Type-independent half of a component storage: a sparse set mapping entities to dense slots.

	  Layout:
	    dense  m_entities[i]   - the entity owning slot i (parallel to the typed component array)
	    sparse page[index]     - entity.index -> dense slot, in 1024-entry (4 KB) pages allocated on demand

	  Lookups are two array reads, no hashing. Pages are only allocated for index ranges that actually
	  hold this component, so a rarely used type costs a few KB instead of MAX_ENTITIES slots.*/
	class SparseSet
	{
	public:
		static constexpr uint32_t NPOS = UINT32_MAX;
		/*Entity indices per sparse page (lookupTable).*/
		static constexpr uint32_t PAGE_BITS = 10;
		static constexpr uint32_t PAGE_SIZE = 1u << PAGE_BITS;
		static constexpr uint32_t PAGE_MASK = PAGE_SIZE - 1;

		SparseSet(uint64_t typeId, std::string_view typeName) : m_typeId(typeId), m_typeName(typeName), m_nameCheck(detail::nameCheck(typeName)) {}
		SparseSet(const SparseSet&) = delete;
		SparseSet& operator=(const SparseSet&) = delete;
		virtual ~SparseSet()
		{
			for (uint32_t* page : m_pages)
				delete[] page;
		}

		/*The lookup tables, for code that finds entities' components itself (a script runtime,
		  without a call per entity): an entity's slot is pages[index >> PAGE_BITS][index & PAGE_MASK]
		  when that page is not null and the slot is not NPOS, and it is the entity's only when
		  entities[slot] equals it (the generation matches). Valid until the storage next attaches,
		  detaches or reorders.*/
		struct LookupTable
		{
			const uint32_t* const* pages = nullptr;
			uint32_t pageCount = 0;
			uint32_t count = 0;
			const Entity* entities = nullptr;
			void* components = nullptr;
			uint32_t stride = 0;
		};
		LookupTable lookupTable() { return { m_pages.data(), static_cast<uint32_t>(m_pages.size()), size(), m_entities.data(), rawData(), componentSize() }; }

		uint64_t typeId() const { return m_typeId; }
		std::string_view typeName() const { return m_typeName; }
		/*detail::nameCheck(typeName()): equal to typeNameCheck<T> for the type T it was made for.*/
		uint64_t nameCheck() const { return m_nameCheck; }

		/*Dense slot of the entity, or NPOS. Checks the generation, so stale entities are never found.*/
		uint32_t slotOf(Entity ent) const
		{
			const uint32_t slot = sparseAt(ent.index);
			return (slot != NPOS && m_entities[slot] == ent) ? slot : NPOS;
		}

		/*Like slotOf, but first tries `hint` (a cheap sequential probe used when iterating storages in step).*/
		uint32_t slotOf(Entity ent, uint32_t hint) const
		{
			if (hint < m_entities.size() && m_entities[hint] == ent)
				return hint;
			return slotOf(ent);
		}

		bool contains(Entity ent) const { return slotOf(ent) != NPOS; }

		uint32_t size() const { return static_cast<uint32_t>(m_entities.size()); }
		bool empty() const { return m_entities.empty(); }

		/*Entities in dense order; entities()[i] owns the component at slot i.*/
		std::span<const Entity> entities() const { return m_entities; }

		/*The group that owns this storage, if any (see ComponentManager::group).*/
		Group* group() const { return m_group; }

		/*Allocates the sparse pages for entity indices [0, indexCount), so attaching to any of them
		  never allocates a page. Costs 4 bytes per index.*/
		void reservePages(uint32_t indexCount)
		{
			if (indexCount == 0)
				return;
			const uint32_t pageCount = ((indexCount - 1) >> PAGE_BITS) + 1;
			if (m_pages.size() < pageCount)
				m_pages.resize(pageCount);
			for (uint32_t page = 0; page < pageCount; ++page)
				if (!m_pages[page])
					allocatePage(page);
		}

		bool hasPageFor(uint32_t index) const
		{
			const uint32_t page = index >> PAGE_BITS;
			return page < m_pages.size() && m_pages[page];
		}

		/*Reorders this storage so the entities it shares with `lead` come first, in lead's dense order.
		  Afterwards a joint walk of both storages reads memory sequentially. O(size of lead).
		  Grouped storages are already kept in order and are left alone.*/
		void alignTo(const SparseSet& lead)
		{
			assertNotIterating();
			if (&lead == this || m_group)
				return;
			uint32_t position = 0;
			for (const Entity ent : lead.entities())
			{
				const uint32_t slot = slotOf(ent);
				if (slot == NPOS)
					continue;
				if (slot != position)
					swapSlots(slot, position);
				++position;
			}
		}

		/*Removes the entity's component (swap-and-pop). Returns false if absent.*/
		virtual bool remove(Entity ent) = 0;

		/*Emits ComponentDetached and then removes. Returns false if absent.*/
		virtual bool removeAndNotify(Entity ent, EventManager& events) = 0;

		/*Removes every component but keeps all capacity, including sparse pages. No events.*/
		virtual void clear() = 0;

		/*Releases unused capacity after many removals.*/
		virtual void shrinkToFit() = 0;

		/*Bytes of heap memory held by this storage (capacity based, including deferred request buffers).*/
		virtual size_t memoryUsage() const = 0;

		virtual size_t capacity() const = 0;

		/* ---- deferred requests (typed command buffer) ---- */
		virtual size_t pendingCount() const = 0;
		virtual void reservePending(size_t count) = 0;
		virtual void clearPending() = 0;
		/*Moves requests from the per-thread shards into the main buffer, shard by shard (end of a parallel section).*/
		virtual void flushShards() = 0;
		/*Records how many queued requests the next applyPending processes (requests queued while applying wait a tick).*/
		virtual void beginApply() = 0;
		virtual void applyPending(ComponentManager& manager, const EntityManager& entities, const StoragePolicy& policy) = 0;

		/* ---- type-erased access (run-time types, raw queries, editors, serializers) ---- */
		virtual uint32_t componentSize() const = 0;
		/*True for a type with no data (a tag): its byte is meaningless, only membership counts.*/
		virtual bool emptyType() const { return false; }
		virtual uint32_t componentAlignment() const = 0;
		/*The run-time type description, or nullptr for a C++ component type.*/
		virtual const RuntimeComponentType* runtimeType() const { return nullptr; }
		/*The entity's component or nullptr.*/
		virtual void* getRaw(Entity ent) = 0;
		const void* getRaw(Entity ent) const { return const_cast<SparseSet*>(this)->getRaw(ent); }
		/*Start of the dense component array (componentSize() bytes per slot, slot i belongs to entities()[i]).*/
		virtual void* rawData() = 0;
		/*Attaches a copy of `source` (a component of this type), or a default one when source is nullptr, and emits
		  the attach event. Returns the stored component, or nullptr if the entity already has one or the type
		  cannot be copied / default constructed.*/
		virtual void* emplaceRaw(ComponentManager& manager, Entity ent, const void* source) = 0;
		/*Deferred versions, thread-safe. With `fixed`, fail instead of growing the request buffer.*/
		virtual bool queueAttachRaw(Entity ent, const void* source, bool fixed) = 0;
		virtual bool queueDetachRaw(Entity ent, bool fixed) = 0;
		/*True if attaching for this entity fits in already allocated memory.*/
		virtual bool canEmplaceWithoutAllocating(Entity ent) const = 0;
		virtual void reserveComponents(size_t count) = 0;

		/* ---- snapshots ---- */
		virtual bool triviallyCopyable() const = 0;
		virtual void writeSnapshot(ByteWriter& writer) const = 0;
		/*apply == false only validates. allowGrow == false fails instead of allocating.*/
		virtual bool readSnapshot(ByteReader& reader, bool apply, bool allowGrow) = 0;

		/*Debug guard: structural changes are not allowed while the storage is being iterated.*/
		struct IterationGuard
		{
			explicit IterationGuard(const SparseSet& set) : m_set(&set) { m_set->m_iterationDepth.fetch_add(1, std::memory_order_relaxed); }
			~IterationGuard() { m_set->m_iterationDepth.fetch_sub(1, std::memory_order_relaxed); }
			IterationGuard(const IterationGuard&) = delete;
			IterationGuard& operator=(const IterationGuard&) = delete;
			const SparseSet* m_set;
		};

#if VECS_DEBUG_CHECKS
		std::weak_ptr<const void> lifetimeToken() const { return m_lifetime; }
#endif

	protected:
		friend class Group;
		friend class ComponentManager;

		/*Swaps two dense slots (component data, owning entity and sparse entries).*/
		virtual void swapSlots(uint32_t a, uint32_t b) = 0;

		uint32_t sparseAt(uint32_t index) const
		{
			const uint32_t page = index >> PAGE_BITS;
			if (page >= m_pages.size() || !m_pages[page])
				return NPOS;
			return m_pages[page][index & PAGE_MASK];
		}

		uint32_t& sparseRef(uint32_t index)
		{
			const uint32_t page = index >> PAGE_BITS;
			if (page >= m_pages.size())
				m_pages.resize(page + 1);
			if (!m_pages[page])
				allocatePage(page);
			return m_pages[page][index & PAGE_MASK];
		}

		void allocatePage(uint32_t page)
		{
			m_pages[page] = new uint32_t[PAGE_SIZE];
			std::fill_n(m_pages[page], PAGE_SIZE, NPOS);
		}

		void assertNotIterating() const
		{
			VECS_ASSERT(m_iterationDepth.load(std::memory_order_relaxed) == 0,
				"Component attached/detached while its storage is being iterated; use the deferred Universe API instead");
		}

		size_t sparseMemoryUsage() const
		{
			size_t bytes = m_pages.capacity() * sizeof(m_pages[0]) + m_entities.capacity() * sizeof(Entity);
			for (const auto& page : m_pages)
				if (page) bytes += PAGE_SIZE * sizeof(uint32_t);
			return bytes;
		}

		inline void notifyAdded(Entity ent);
		inline void notifyRemoving(Entity ent);

		std::vector<Entity> m_entities;
		/*Owned pages (freed by the destructor), as plain pointers so lookupTable() can hand the
		  table out as it is; null where no entity index of that page has the type.*/
		std::vector<uint32_t*> m_pages;
		mutable std::atomic<uint32_t> m_iterationDepth{ 0 };
		Group* m_group = nullptr;
		uint64_t m_typeId;
		std::string_view m_typeName;
		uint64_t m_nameCheck;
#if VECS_DEBUG_CHECKS
		std::shared_ptr<const void> m_lifetime = std::make_shared<char>(char{});
#endif
	};

	/*An owning group keeps every entity that has ALL of its component types at the front of each of those
	  storages, at the same slot in every one: slots [0, size()) of every owned storage line up.
	  Iterating the group is therefore a linear walk over parallel arrays with no lookups, as fast as a
	  single-type loop. The cost is a few slot swaps when a grouped component is attached or detached.
	  A storage can belong to at most one group. Create groups with Universe::group<A, B, ...>().*/
	class Group
	{
	public:
		explicit Group(std::vector<SparseSet*> owned) : m_owned(std::move(owned)) {}

		/*Number of entities that have every owned component.*/
		uint32_t size() const { return m_size; }

		std::span<SparseSet* const> owned() const { return m_owned; }

		bool owns(const SparseSet* storage) const
		{
			return std::find(m_owned.begin(), m_owned.end(), storage) != m_owned.end();
		}

		/*True if the entity has every owned component.*/
		bool contains(Entity ent) const
		{
			const uint32_t slot = m_owned[0]->slotOf(ent);
			return slot != SparseSet::NPOS && slot < m_size;
		}

		/*Combined identity of the owned types (used to validate snapshots).*/
		uint64_t signature() const
		{
			uint64_t s = 0;
			for (const SparseSet* storage : m_owned)
				s ^= storage->typeId() * 0x9E3779B97F4A7C15ull;
			return s;
		}

		/*Called after a component of an owned type was added to `ent`.*/
		void onAdded(Entity ent)
		{
			for (SparseSet* storage : m_owned)
				if (!storage->contains(ent))
					return;
			if (m_owned[0]->slotOf(ent) < m_size)
				return;
			for (SparseSet* storage : m_owned)
			{
				const uint32_t slot = storage->slotOf(ent);
				if (slot != m_size)
					storage->swapSlots(slot, m_size);
			}
			++m_size;
		}

		/*Called before a component of an owned type is removed from `ent`.*/
		void onRemoving(Entity ent)
		{
			if (!contains(ent))
				return;
			--m_size;
			for (SparseSet* storage : m_owned)
			{
				const uint32_t slot = storage->slotOf(ent);
				if (slot != m_size)
					storage->swapSlots(slot, m_size);
			}
		}

		/*Brings every entity that already has all owned components into the group.*/
		void build()
		{
			m_size = 0;
			SparseSet* smallest = m_owned[0];
			for (SparseSet* storage : m_owned)
				if (storage->size() < smallest->size())
					smallest = storage;
			for (uint32_t i = 0; i < smallest->size(); ++i)
				onAdded(smallest->entities()[i]);
		}

		void reset() { m_size = 0; }
		void setSize(uint32_t size) { m_size = size; }

	private:
		std::vector<SparseSet*> m_owned;
		uint32_t m_size = 0;
	};

	inline void SparseSet::notifyAdded(Entity ent)
	{
		if (m_group)
			m_group->onAdded(ent);
	}

	inline void SparseSet::notifyRemoving(Entity ent)
	{
		if (m_group)
			m_group->onRemoving(ent);
	}

	/*Stores every component of one type contiguously in a 64-byte aligned array, so iterating a type is a
	  linear walk over packed memory and chunks are SIMD friendly. Removal swaps the last element into the
	  hole to keep the array packed. Raw pointers/references into the storage are invalidated by attach
	  (growth), detach (swap) and group reordering; use ComponentHandle to keep a reference across frames.*/
	template<isComponentType ComponentType>
	class ComponentStorage final : public SparseSet
	{
	public:
		using Allocator = AlignedAllocator<ComponentType>;

		ComponentStorage() : SparseSet(typeHash<ComponentType>, VECS::typeName<ComponentType>()) {}

		/*Constructs a component in place. Returns nullptr if the entity already has one.*/
		template<typename... Args>
		ComponentType* emplace(Entity ent, Args&&... args)
		{
			VECS_ASSERT(!ent.isNull(), "Cannot attach a component to a null entity");
			assertNotIterating();
			if (sparseAt(ent.index) != NPOS)
				return nullptr;

			m_entities.push_back(ent);
			try
			{
				if constexpr (std::is_constructible_v<ComponentType, Args...>)
					m_components.emplace_back(std::forward<Args>(args)...);
				else if constexpr (std::is_constructible_v<ComponentType, Component, Args...>)
					/*Aggregate with no constructor: supply the empty Component base so
					  emplace<Position>(e, 1, 2, 3) initialises x, y, z (C++20 parenthesised aggregate init).*/
					m_components.emplace_back(Component{}, std::forward<Args>(args)...);
				else
					static_assert(std::is_constructible_v<ComponentType, Args...>,
						"Component cannot be constructed from these arguments");
			}
			catch (...)
			{
				m_entities.pop_back();
				throw;
			}
			const uint32_t slot = static_cast<uint32_t>(m_entities.size() - 1);
			sparseRef(ent.index) = slot;
			notifyAdded(ent);
			return &m_components[sparseAt(ent.index)];
		}

		/*Returns the entity's component or nullptr.*/
		ComponentType* get(Entity ent)
		{
			const uint32_t slot = slotOf(ent);
			return slot != NPOS ? &m_components[slot] : nullptr;
		}

		const ComponentType* get(Entity ent) const
		{
			const uint32_t slot = slotOf(ent);
			return slot != NPOS ? &m_components[slot] : nullptr;
		}

		ComponentType& atSlot(uint32_t slot) { return m_components[slot]; }
		const ComponentType& atSlot(uint32_t slot) const { return m_components[slot]; }

		/*All components in dense order; components()[i] belongs to entities()[i]. 64-byte aligned.*/
		std::span<ComponentType> components() { return m_components; }
		std::span<const ComponentType> components() const { return m_components; }

		bool remove(Entity ent) override
		{
			if (slotOf(ent) == NPOS)
				return false;
			assertNotIterating();
			notifyRemoving(ent); /*may move the entity to the end of the group range*/

			const uint32_t slot = slotOf(ent);
			const uint32_t last = static_cast<uint32_t>(m_entities.size() - 1);
			if (slot != last)
			{
				m_components[slot] = std::move(m_components[last]);
				m_entities[slot] = m_entities[last];
				sparseRef(m_entities[slot].index) = slot;
			}
			m_components.pop_back();
			m_entities.pop_back();
			sparseRef(ent.index) = NPOS;
			return true;
		}

		bool removeAndNotify(Entity ent, EventManager& events) override
		{
			if (!contains(ent))
				return false;
			if (events.hasListeners<Events::ComponentDetached<ComponentType>>())
			{
				Events::ComponentDetached<ComponentType> e;
				e.entity = ent;
				e.component = ComponentHandle<ComponentType>(this, ent);
				events.emitEvent(e);
			}
			return remove(ent); /*a listener may already have removed it*/
		}

		void clear() override
		{
			assertNotIterating();
			for (const Entity ent : m_entities)
				sparseRef(ent.index) = NPOS;
			m_components.clear();
			m_entities.clear();
			if (m_group)
				m_group->reset();
		}

		/*True if emplacing for this entity fits in the already allocated memory.*/
		bool canEmplaceWithoutAllocating(Entity ent) const override
		{
			return m_components.size() < m_components.capacity()
				&& m_entities.size() < m_entities.capacity()
				&& hasPageFor(ent.index);
		}

		void reserve(size_t count)
		{
			m_components.reserve(count);
			m_entities.reserve(count);
		}

		void shrinkToFit() override
		{
			m_components.shrink_to_fit();
			m_entities.shrink_to_fit();
			m_pending.shrink_to_fit();
			for (auto& shard : m_shards)
				shard.ops.shrink_to_fit();
		}

		size_t capacity() const override { return m_components.capacity(); }

		/* ---- type-erased access ---- */

		uint32_t componentSize() const override { return static_cast<uint32_t>(sizeof(ComponentType)); }
		uint32_t componentAlignment() const override { return static_cast<uint32_t>(alignof(ComponentType)); }
		void* getRaw(Entity ent) override { return get(ent); }
		void* rawData() override { return m_components.data(); }
		void reserveComponents(size_t count) override { reserve(count); }

		/*Defined in component_manager.hpp (needs the complete ComponentManager).*/
		void* emplaceRaw(ComponentManager& manager, Entity ent, const void* source) override;

		/*Raw attaches copy from a component of this type, or default construct one when there is no data.*/
		static bool supportsRawAttach(const void* source)
		{
			const bool supported = source ? std::is_copy_constructible_v<ComponentType> : std::is_default_constructible_v<ComponentType>;
			VECS_ASSERT(supported, "Raw attach needs a copyable (or, without data, default constructible) component type");
			return supported;
		}

		bool queueAttachRaw(Entity ent, const void* source, bool fixed) override
		{
			if (!supportsRawAttach(source))
				return false;
			if constexpr (std::is_copy_constructible_v<ComponentType>)
				if (source)
					return queueAttach(ent, ComponentType(*static_cast<const ComponentType*>(source)), fixed);
			if constexpr (std::is_default_constructible_v<ComponentType>)
				return queueAttach(ent, ComponentType{}, fixed);
			else
				return false;
		}

		bool queueDetachRaw(Entity ent, bool fixed) override { return queueDetach(ent, fixed); }

		size_t memoryUsage() const override
		{
			size_t shardBytes = 0;
			for (const auto& shard : m_shards)
				shardBytes += shard.ops.capacity() * sizeof(PendingOp);
			return sparseMemoryUsage() + m_components.capacity() * sizeof(ComponentType) + (m_pending.capacity()) * sizeof(PendingOp) + shardBytes;
		}

		/* ---- deferred requests ---- */

		/*Thread-safe. With `fixed`, fails instead of growing the request buffer.*/
		bool queueAttach(Entity ent, ComponentType&& value, bool fixed)
		{
			std::lock_guard lock(m_pendingLock);
			if (fixed && m_pending.size() >= m_pending.capacity())
				return false;
			m_pending.push_back(PendingOp{ ent, std::optional<ComponentType>(std::move(value)), detail::nextRequestKey() });
			return true;
		}

		/*Thread-safe. With `fixed`, fails instead of growing the request buffer.*/
		bool queueDetach(Entity ent, bool fixed)
		{
			std::lock_guard lock(m_pendingLock);
			if (fixed && m_pending.size() >= m_pending.capacity())
				return false;
			m_pending.push_back(PendingOp{ ent, std::nullopt, detail::nextRequestKey() });
			return true;
		}

		/*Thread-safe, contention-free variants for parallel sections (per-thread shard, always grows).*/
		void queueAttachSharded(Entity ent, ComponentType&& value)
		{
			Shard& shard = m_shards[detail::threadShard()];
			std::lock_guard lock(shard.lock);
			shard.ops.push_back(PendingOp{ ent, std::optional<ComponentType>(std::move(value)), detail::nextRequestKey() });
		}

		void queueDetachSharded(Entity ent)
		{
			Shard& shard = m_shards[detail::threadShard()];
			std::lock_guard lock(shard.lock);
			shard.ops.push_back(PendingOp{ ent, std::nullopt, detail::nextRequestKey() });
		}

		void flushShards() override
		{
			for (auto& shard : m_shards)
			{
				std::lock_guard shardLock(shard.lock);
				if (shard.ops.empty())
					continue;
				std::lock_guard lock(m_pendingLock);
				for (auto& op : shard.ops)
					m_pending.push_back(std::move(op));
				shard.ops.clear();
			}
		}

		size_t pendingCount() const override
		{
			size_t n = 0;
			for (const auto& shard : m_shards)
			{
				std::lock_guard shardLock(shard.lock);
				n += shard.ops.size();
			}
			std::lock_guard lock(m_pendingLock);
			return n + m_pending.size();
		}

		void reservePending(size_t count) override
		{
			m_pending.reserve(count);
			m_sortScratch.reserve(count);
		}

		void clearPending() override
		{
			for (auto& shard : m_shards)
			{
				std::lock_guard shardLock(shard.lock);
				shard.ops.clear();
			}
			std::lock_guard lock(m_pendingLock);
			m_pending.clear();
			m_applyCount = 0;
		}

		void beginApply() override
		{
			/*Shards are already merged; put requests in key order so the thread that queued them doesn't matter.*/
			detail::stableSort(m_pending, m_sortScratch, [](const PendingOp& a, const PendingOp& b) { return a.key < b.key; });
			m_applyCount = m_pending.size();
		}

		/*Defined in component_manager.hpp (needs the complete ComponentManager).*/
		void applyPending(ComponentManager& manager, const EntityManager& entities, const StoragePolicy& policy) override;

		/* ---- snapshots ---- */

		bool triviallyCopyable() const override { return std::is_trivially_copyable_v<ComponentType>; }
		bool emptyType() const override { return std::is_empty_v<ComponentType>; }

		void writeSnapshot(ByteWriter& writer) const override
		{
			if constexpr (std::is_trivially_copyable_v<ComponentType>)
			{
				writer.array(m_entities);
				writer.bytes(m_components.data(), m_components.size() * sizeof(ComponentType));
				writer.value(m_group ? m_group->signature() : uint64_t(0));
				writer.value(m_group ? m_group->size() : uint32_t(0));
			}
			else
			{
				(void)writer;
				VECS_ASSERT(false, "Component type is not trivially copyable and cannot be snapshotted");
			}
		}

		bool readSnapshot(ByteReader& reader, bool apply, bool allowGrow) override
		{
			if constexpr (std::is_trivially_copyable_v<ComponentType> && std::is_default_constructible_v<ComponentType>)
			{
				uint64_t count = 0;
				if (!reader.arrayCount(count, sizeof(Entity)))
					return false;
				if (!allowGrow && (count > m_entities.capacity() || count > m_components.capacity()))
					return false;
				const size_t n = static_cast<size_t>(count);

				if (!apply)
				{
					uint64_t signature = 0;
					uint32_t groupSize = 0;
					return reader.skip(n * sizeof(Entity)) && reader.skip(n * sizeof(ComponentType))
						&& reader.value(signature) && reader.value(groupSize)
						&& signature == (m_group ? m_group->signature() : uint64_t(0)) && groupSize <= count;
				}

				for (const Entity ent : m_entities)
					sparseRef(ent.index) = NPOS;
				m_entities.resize(n);
				m_components.resize(n);
				if (!reader.bytes(m_entities.data(), n * sizeof(Entity)) || !reader.bytes(m_components.data(), n * sizeof(ComponentType)))
					return false;
				for (uint32_t slot = 0; slot < n; ++slot)
					sparseRef(m_entities[slot].index) = slot;
				uint64_t signature = 0;
				uint32_t groupSize = 0;
				if (!reader.value(signature) || !reader.value(groupSize))
					return false;
				if (m_group)
					m_group->setSize(groupSize);
				return true;
			}
			else
			{
				(void)reader; (void)apply; (void)allowGrow;
				return false;
			}
		}

	protected:
		void swapSlots(uint32_t a, uint32_t b) override
		{
			using std::swap;
			swap(m_components[a], m_components[b]);
			swap(m_entities[a], m_entities[b]);
			sparseRef(m_entities[a].index) = a;
			sparseRef(m_entities[b].index) = b;
		}

	private:
		struct PendingOp
		{
			Entity entity;
			std::optional<ComponentType> value; /*empty = detach*/
			RequestKey key;
		};

		std::vector<ComponentType, Allocator> m_components;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) /*padded due to alignas: intended, one cache line per shard*/
#endif
		struct alignas(64) Shard
		{
			mutable SpinLock lock;
			std::vector<PendingOp> ops;
		};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

		std::vector<PendingOp> m_pending;
		std::vector<PendingOp> m_sortScratch;
		std::array<Shard, detail::REQUEST_SHARDS> m_shards;
		size_t m_applyCount = 0;
		mutable SpinLock m_pendingLock;
	};

	namespace detail
	{
		/*Creates the storage of a run-time component type (implemented in the library). Returns nullptr if the
		  description is invalid (empty name, zero size, alignment not a power of two, size not a multiple of it).*/
		VECS_API std::unique_ptr<SparseSet> createRuntimeStorage(const RuntimeComponentDesc& desc);
	}
}
