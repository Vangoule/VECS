#pragma once
#include "event.hpp"
#include "../entity/entity.hpp"
#include "../component/component.hpp"
#include "../component/component_handle.hpp"

namespace VECS
{
	namespace Events
	{
		/*Emitted immediately after an entity is created.*/
		struct EntityCreated : public Event
		{
			Entity entity;
		};

		/*Emitted before an entity is destroyed, while it and its components are still accessible.*/
		struct EntityRemoved : public Event
		{
			Entity entity;
		};

		/*Emitted after a component is attached.*/
		template<isComponentType ComponentType>
		struct ComponentAttached : public Event
		{
			Entity entity;
			ComponentHandle<ComponentType> component;
		};

		/*Emitted after a run-time component (registerRuntimeComponent) is attached. C++ component types emit
		  ComponentAttached<T> instead, also when attached through the raw API.*/
		struct RuntimeComponentAttached : public Event
		{
			Entity entity;
			uint64_t typeId = 0;
		};

		/*Emitted before a run-time component is detached, while it is still accessible.*/
		struct RuntimeComponentDetached : public Event
		{
			Entity entity;
			uint64_t typeId = 0;
		};

		/*Emitted before a component is detached; the handle is valid for the duration of the callback.*/
		template<isComponentType ComponentType>
		struct ComponentDetached : public Event
		{
			Entity entity;
			ComponentHandle<ComponentType> component;
		};
	}
}
