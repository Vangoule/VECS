#pragma once
#include "../core/event_manager.hpp"
#include "../core/events.hpp"
#include "../core/snapshot.hpp"
#include "../core/type_id.hpp"
#include "../entity/entity_manager.hpp"
#include "component.hpp"
#include "component_handle.hpp"
#include "component_storage.hpp"

#include <algorithm>
#include <memory>
#include <vector>

namespace VECS
{
	/*Owns one ComponentStorage per component type, found by the type's compile-time hash (DLL safe).
	  Storages belong to this manager, so each Universe has its own components.
	  Does not check entity liveness; Universe does that.*/
	class ComponentManager
	{
	public:
		explicit ComponentManager(EventManager& eventManager) : m_eventManager(eventManager) {}
		ComponentManager(const ComponentManager&) = delete;
		ComponentManager& operator=(const ComponentManager&) = delete;

		/*Constructs a component in place. Returns a null handle if the entity already has one.*/
		template<isComponentType ComponentType, typename... Args>
		ComponentHandle<ComponentType> emplaceComponent(Entity ent, Args&&... args)
		{
			auto& storage = getComponentStorage<ComponentType>();
			if (!storage.emplace(ent, std::forward<Args>(args)...))
				return {};

			ComponentHandle<ComponentType> handle(&storage, ent);
			if (m_eventManager.hasListeners<Events::ComponentAttached<ComponentType>>())
			{
				Events::ComponentAttached<ComponentType> e;
				e.entity = ent;
				e.component = handle;
				m_eventManager.emitEvent(e);
			}
			return handle;
		}

		/*Attach a component, returns a handle to the stored data if successful, a null handle otherwise.*/
		template<isComponentType ComponentType>
		ComponentHandle<ComponentType> attachComponent(Entity ent, ComponentType comp)
		{
			return emplaceComponent<ComponentType>(ent, std::move(comp));
		}

		/*Detach a component (emits ComponentDetached first), returns true if it existed.*/
		template<isComponentType ComponentType>
		bool detachComponent(Entity ent)
		{
			auto* storage = findStorage<ComponentType>();
			return storage && storage->removeAndNotify(ent, m_eventManager);
		}

		/*Returns a handle to the entity's component, null if it has none.*/
		template<isComponentType ComponentType>
		ComponentHandle<ComponentType> getHandleFromEntity(Entity ent)
		{
			auto* storage = findStorage<ComponentType>();
			return (storage && storage->contains(ent)) ? ComponentHandle<ComponentType>(storage, ent) : ComponentHandle<ComponentType>{};
		}

		template<isComponentType ComponentType>
		ComponentType* getComponent(Entity ent)
		{
			auto* storage = findStorage<ComponentType>();
			return storage ? storage->get(ent) : nullptr;
		}

		template<isComponentType ComponentType>
		bool hasComponent(Entity ent) const
		{
			const auto* storage = findStorage<ComponentType>();
			return storage && storage->contains(ent);
		}

		/*Returns the storage for a type, creating it on first use. Not thread-safe when it creates.*/
		template<isComponentType ComponentType>
		ComponentStorage<ComponentType>& getComponentStorage()
		{
			if (auto* existing = findStorage<ComponentType>())
				return *existing;
			auto& slot = m_storages[typeHash<ComponentType>];
			slot = std::make_unique<ComponentStorage<ComponentType>>();
			m_list.push_back(slot.get());
			return static_cast<ComponentStorage<ComponentType>&>(*slot);
		}

		/*Returns the storage for a type, or nullptr if nothing of that type was ever attached.*/
		template<isComponentType ComponentType>
		ComponentStorage<ComponentType>* findStorage()
		{
			auto* slot = m_storages.find(typeHash<ComponentType>);
			if (!slot)
				return nullptr;
#if VECS_DEBUG_CHECKS
			VECS_ASSERT((*slot)->typeName() == typeName<ComponentType>(),
				"Two component types have the same type hash (same fully qualified name?)");
#endif
			return static_cast<ComponentStorage<ComponentType>*>(slot->get());
		}

		template<isComponentType ComponentType>
		const ComponentStorage<ComponentType>* findStorage() const
		{
			return const_cast<ComponentManager*>(this)->findStorage<ComponentType>();
		}

		SparseSet* findStorage(uint64_t typeId)
		{
			auto* slot = m_storages.find(typeId);
			return slot ? slot->get() : nullptr;
		}

		/*Every storage, in creation order.*/
		std::span<SparseSet* const> storages() const { return m_list; }

		/*Detaches every component from the entity, emitting ComponentDetached for each.*/
		void detachAll(Entity ent)
		{
			/*Index loop: a listener may create a new storage.*/
			for (size_t i = 0; i < m_list.size(); ++i)
				m_list[i]->removeAndNotify(ent, m_eventManager);
		}

		/*Detaches every component without events (used when nobody listens).*/
		void detachAllSilently(Entity ent)
		{
			for (SparseSet* storage : m_list)
				storage->remove(ent);
		}

		/*True if any storage has listeners for ComponentDetached. Cached per call site by the caller.*/
		EventManager& events() { return m_eventManager; }

		/*Removes all components of all types (and queued requests) without emitting events.*/
		void clear()
		{
			for (SparseSet* storage : m_list)
			{
				storage->clear();
				storage->clearPending();
			}
		}

		/*Extends the sparse pages of every existing storage to cover entity indices [0, indexCount).*/
		void reservePages(uint32_t indexCount)
		{
			for (SparseSet* storage : m_list)
				storage->reservePages(indexCount);
		}

		/*Reserves the deferred request buffer of every existing storage.*/
		void reservePending(size_t count)
		{
			for (SparseSet* storage : m_list)
				storage->reservePending(count);
		}

		void flushShards()
		{
			for (SparseSet* storage : m_list)
				storage->flushShards();
		}

		size_t pendingCount() const
		{
			size_t n = 0;
			for (const SparseSet* storage : m_list)
				n += storage->pendingCount();
			return n;
		}

		/*Applies every storage's queued attach/detach requests (Universe::tick).*/
		void applyPending(const EntityManager& entities, const StoragePolicy& policy)
		{
			const size_t count = m_list.size();
			for (size_t i = 0; i < count; ++i)
				m_list[i]->beginApply();
			for (size_t i = 0; i < count; ++i)
				m_list[i]->applyPending(*this, entities, policy);
		}

		/* ---------------- Groups ---------------- */

		/*Returns the owning group of exactly these types, creating it on first use. Returns nullptr if one of
		  the storages already belongs to a different group (a storage can only be ordered one way).*/
		template<isComponentType... ComponentTypes>
		Group* group()
		{
			static_assert(sizeof...(ComponentTypes) >= 2, "A group needs at least two component types");
			static_assert(detail::areUnique<ComponentTypes...>, "Group component types must be unique");
			SparseSet* owned[] = { &getComponentStorage<ComponentTypes>()... };

			Group* existing = owned[0]->group();
			if (existing && existing->owned().size() == sizeof...(ComponentTypes)
				&& std::all_of(std::begin(owned), std::end(owned), [&](SparseSet* s) { return s->group() == existing; }))
				return existing;
			for (SparseSet* storage : owned)
			{
				if (storage->group())
				{
					VECS_ASSERT(false, "A component type can only belong to one group");
					return nullptr;
				}
				storage->assertNotIterating();
			}

			auto newGroup = std::make_unique<Group>(std::vector<SparseSet*>(std::begin(owned), std::end(owned)));
			for (SparseSet* storage : owned)
				storage->m_group = newGroup.get();
			newGroup->build();
			m_groups.push_back(std::move(newGroup));
			return m_groups.back().get();
		}

		/*The group owning exactly these types, or nullptr.*/
		template<isComponentType... ComponentTypes>
		Group* findGroup()
		{
			const SparseSet* owned[] = { findStorage<ComponentTypes>()... };
			for (const SparseSet* s : owned)
				if (!s || !s->group())
					return nullptr;
			Group* g = owned[0]->group();
			for (const SparseSet* s : owned)
				if (s->group() != g)
					return nullptr;
			return g->owned().size() == sizeof...(ComponentTypes) ? g : nullptr;
		}

		size_t groupCount() const { return m_groups.size(); }

		/* ---------------- Snapshots ---------------- */

		/*False if a storage holding components is not trivially copyable.*/
		bool canSnapshot() const
		{
			for (const SparseSet* storage : m_list)
				if (!storage->empty() && !storage->triviallyCopyable())
					return false;
			return true;
		}

		void writeSnapshot(ByteWriter& writer) const
		{
			uint32_t count = 0;
			for (const SparseSet* storage : m_list)
				count += storage->triviallyCopyable() ? 1 : 0;
			writer.value(count);
			for (const SparseSet* storage : m_list)
			{
				if (!storage->triviallyCopyable())
					continue;
				writer.value(storage->typeId());
				storage->writeSnapshot(writer);
			}
		}

		/*Validates (apply == false) or applies a component block. Storages missing from the snapshot are cleared.
		  Every type in the snapshot must already have a storage (attach, reserve or registerComponents it first).*/
		bool readSnapshot(ByteReader& reader, bool apply, bool allowGrow)
		{
			uint32_t count = 0;
			if (!reader.value(count))
				return false;
			if (apply)
				for (SparseSet* storage : m_list)
					storage->clear();
			for (uint32_t i = 0; i < count; ++i)
			{
				uint64_t typeId = 0;
				if (!reader.value(typeId))
					return false;
				SparseSet* storage = findStorage(typeId);
				if (!storage || !storage->triviallyCopyable() || !storage->readSnapshot(reader, apply, allowGrow))
					return false;
			}
			return true;
		}

		void shrinkToFit()
		{
			for (SparseSet* storage : m_list)
				storage->shrinkToFit();
		}

		/*Total heap memory used by all component storages.*/
		size_t memoryUsage() const
		{
			size_t bytes = m_storages.memoryUsage() + m_list.capacity() * sizeof(SparseSet*);
			for (const SparseSet* storage : m_list)
				bytes += storage->memoryUsage() + 160 /*approximate object size*/;
			return bytes;
		}

	private:
		EventManager& m_eventManager;
		detail::TypeMap<std::unique_ptr<SparseSet>> m_storages; /*keyed by component type hash*/
		std::vector<SparseSet*> m_list;                         /*creation order, for deterministic iteration*/
		std::vector<std::unique_ptr<Group>> m_groups;
	};

	template<isComponentType ComponentType>
	void ComponentStorage<ComponentType>::applyPending(ComponentManager& manager, const EntityManager& entities, const StoragePolicy& policy)
	{
		const size_t count = m_applyCount;
		if (count == 0)
			return;
		m_applyCount = 0;

		size_t processed = 0;
		struct Cleanup
		{
			ComponentStorage& storage;
			size_t& processed;
			~Cleanup()
			{
				std::lock_guard lock(storage.m_pendingLock);
				storage.m_pending.erase(storage.m_pending.begin(), storage.m_pending.begin() + static_cast<std::ptrdiff_t>(processed));
			}
		} cleanup{ *this, processed };

		/*Requests are applied in the order they were queued. Event listeners may queue more requests; those are
		  appended after `count` and wait for the next tick.*/
		while (processed < count)
		{
			Entity ent;
			std::optional<ComponentType> value;
			{
				std::lock_guard lock(m_pendingLock);
				ent = m_pending[processed].entity;
				value = std::move(m_pending[processed].value);
			}
			++processed;
			if (!entities.isAlive(ent))
				continue; /*destroyed before the request was applied*/

			if (value)
			{
				if (contains(ent))
					continue;
				if (policy.fixed && !canEmplaceWithoutAllocating(ent))
				{
					policy.reportOverflow("VECS: component storage is at its reserved capacity (GrowthPolicy::Fixed)");
					continue;
				}
				manager.emplaceComponent<ComponentType>(ent, std::move(*value));
			}
			else
			{
				removeAndNotify(ent, manager.events());
			}
		}
	}
}
