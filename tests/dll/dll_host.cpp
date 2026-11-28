// Checks that component, event and resource type IDs agree across a DLL / shared library boundary.
#include "dll_shared.hpp"

#include <cstdio>

int main()
{
	VECS::EventManager events;
	VECS::Universe universe(events);
	VECS::Entity e = universe.createEntity();
	universe.emplaceComponent<DllPosition>(e, DllPosition{ {}, 1.0f, 2.0f });
	universe.setResource<int>(5);
	int received = 0;
	auto sub = events.subscribe<DllEvent>([&](const DllEvent& ev) { received = ev.value; });

	const int moduleResult = moduleWork(&universe, e);
	const DllHealth* health = universe.getComponent<DllHealth>(e);
	const bool ok = moduleResult == 0 && health && health->hp == 42 && universe.getComponent<DllPosition>(e)->x == 2.0f && received == 7;
	std::printf("  [%s] type IDs agree across module boundary (module result %d)\n", ok ? "PASS" : "FAIL", moduleResult);
	return ok ? 0 : 1;
}
