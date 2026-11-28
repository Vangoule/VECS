#pragma once
#include "../core/config.hpp"
#include "../entity/entity.hpp"
#include "component.hpp"

#if VECS_DEBUG_CHECKS
#include <memory>
#endif

namespace VECS
{
	template<isComponentType ComponentType>
	class ComponentStorage;

	/*A safe, long-lived reference to an entity's component. It stores the storage and entity rather than a
	  raw pointer, so it never dangles when storage grows or components are swapped during removal; it simply
	  becomes null once the component is detached or the entity destroyed. Each access is one O(1) lookup.
	  For hot loops prefer Universe::eachComponent / eachEntity, which pass ComponentType& directly.
	  Handles must not outlive the Universe that created them; debug builds (VECS_DEBUG_CHECKS) detect
	  that and assert instead of reading freed memory.*/
	template<isComponentType ComponentType>
	class ComponentHandle
	{
	public:
		ComponentHandle() = default;

		ComponentHandle(ComponentStorage<ComponentType>* storage, Entity entity)
			: m_storage(storage), m_entity(entity)
		{
#if VECS_DEBUG_CHECKS
			if (storage)
				m_lifetime = storage->lifetimeToken();
#endif
		}

		/*Returns the component, or nullptr if it no longer exists.*/
		ComponentType* get() const
		{
			if (!m_storage)
				return nullptr;
#if VECS_DEBUG_CHECKS
			VECS_ASSERT(!m_lifetime.expired(), "ComponentHandle used after its Universe was destroyed");
#endif
			return m_storage->get(m_entity);
		}

		ComponentType* operator->() const
		{
			ComponentType* component = get();
			VECS_ASSERT(component != nullptr, "Dereferencing a null ComponentHandle");
			return component;
		}

		ComponentType& operator*() const { return *operator->(); }

		ComponentType& component() const { return *operator->(); }

		bool isNullPtr() const { return get() == nullptr; }

		explicit operator bool() const { return get() != nullptr; }

		Entity entity() const { return m_entity; }

		friend bool operator==(const ComponentHandle& a, const ComponentHandle& b)
		{
			return a.m_storage == b.m_storage && a.m_entity == b.m_entity;
		}

	private:
		ComponentStorage<ComponentType>* m_storage = nullptr;
		Entity m_entity{};
#if VECS_DEBUG_CHECKS
		std::weak_ptr<const void> m_lifetime;
#endif
	};
}
