#pragma once
#include <cstdint>
#include <functional>

namespace VECS
{
	/* An entity is an index into the entity tables plus a generation. The generation is bumped every time
	   an index is recycled, so a stale Entity held from before a destroy can never alias the new entity
	   that reuses its index. It is a distinct type, so it cannot be mixed up with plain integers. */
	struct Entity
	{
		static constexpr uint32_t INVALID_INDEX = UINT32_MAX;

		uint32_t index = INVALID_INDEX;
		uint32_t generation = 0;

		constexpr bool isNull() const { return index == INVALID_INDEX; }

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
