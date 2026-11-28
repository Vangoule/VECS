#pragma once
#include <concepts>

namespace VECS
{
	/*Empty tag base for events; derive from it to opt a type in to the event system.*/
	struct Event
	{
	};

	template<typename T>
	concept isEventType = std::derived_from<T, Event> && std::is_object_v<T> && !std::is_const_v<T>;
}
