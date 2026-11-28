#define VECS_TEST_BUILDING_MODULE
#include "dll_shared.hpp"

extern "C" VECS_TEST_API int moduleWork(VECS::Universe* universe, VECS::Entity entity)
{
	/* Templates are instantiated in this module, so type IDs computed here must match the host's. */
	if (!universe->hasComponent<DllPosition>(entity)) /*attached by the host*/
		return 1;
	universe->getComponent<DllPosition>(entity)->x += 1.0f;
	if (!universe->emplaceComponent<DllHealth>(entity, DllHealth{ {}, 42 }))
		return 2;
	DllEvent e;
	e.value = 7;
	universe->getEventManager()->emitEvent(e);
	const int* bonus = universe->getResource<int>();
	return bonus && *bonus == 5 ? 0 : 3;
}
