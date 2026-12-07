#pragma once
#include <cstdint>
#include <functional>

namespace VECS
{
	/* An entity is an index into the entity tables plus a generation. The generation is bumped every time
	   an index is recycled, so a stale Entity held from before a destroy can never alias the new entity
	   that reuses its index. It is a distinct type, so it cannot be mixed up with plain integers.
	   Live entities' generations start at 1, so generation 0 is null: an Entity of zero bytes (a
	   zero-filled component, one made in another language, memset memory) is null, never entity 0. */
	struct Entity
	{
		/*More indices than any universe has; also the default limit on how many it may make.*/
		static constexpr uint32_t INVALID_INDEX = UINT32_MAX;

		uint32_t index = 0;
		uint32_t generation = 0;

		constexpr bool isNull() const { return generation == 0; }

		friend constexpr bool operator==(const Entity&, const Entity&) = default;
	};

	/* A default constructed Entity; never refers to a live entity. */
	inline constexpr Entity NULL_ENTITY{};
}

template<>
struct std::hash<VECS::Entity>
{
	size_t operator()(const VECS::Entity& e) const noexcept
	{
		return std::hash<uint64_t>{}((uint64_t(e.generation) << 32) | e.index);
	}
};
