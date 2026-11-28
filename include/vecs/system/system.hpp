#pragma once
#include "system_access.hpp"

namespace VECS
{
	class Universe;
	class EventManager;

	/*When a system runs within ECS::tick.*/
	enum class UpdatePhase
	{
		/*Zero or more times per tick with a constant dt (ECSConfig::fixedTimestep): physics, gameplay, netcode.*/
		Fixed,
		/*Once per tick with the frame's dt: animation, rendering preparation, UI.*/
		Variable,
	};

	struct SystemOptions
	{
		/*Lower runs first within a phase; equal priorities keep registration order.*/
		int priority = 0;
		UpdatePhase phase = UpdatePhase::Variable;
	};

	/*Base class for systems. Only tick() is required; the other hooks are optional.
	  m_universe is null while the ECS has no universe; systems are not ticked in that state.*/
	class System
	{
	public:
		System() = default;
		virtual ~System() = default;

		/*Called once when the system is registered.*/
		virtual void init() {}

		/*Called once when the system is removed or the ECS is destroyed.*/
		virtual void shutdown() {}

		/*dt: seconds since the last call (the fixed timestep for UpdatePhase::Fixed systems).*/
		virtual void tick(float dt) = 0;

		/*Declares what tick() touches so the SystemManager can run non-conflicting systems in parallel, e.g.
		      void declareAccess(VECS::SystemAccess& access) override { access.writes<Position>().reads<Velocity>(); }
		  Systems that declare nothing are exclusive: they run alone on the main thread and may do anything.
		  A non-exclusive system runs inside a parallel section, so it must use the deferred API
		  (attachComponent, destroyEntity, defer, EventManager::queueEvent) for structural changes and events.
		  Called once on registration.*/
		virtual void declareAccess(SystemAccess& access) { (void)access; }

		void setUniverse(Universe* universe) { m_universe = universe; }
		void setEventManager(EventManager* eventManager) { m_eventManager = eventManager; }

	protected:
		Universe* m_universe = nullptr;
		EventManager* m_eventManager = nullptr;
	};
}
