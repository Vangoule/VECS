#pragma once
#include "../core/config.hpp"
#include "../core/type_id.hpp"
#include "../entity/entity.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/* Run-time component types and type-erased ("raw") access.

   A run-time component type is described by data instead of a C++ type: an ID, a name, a size and an
   alignment. It is for components defined outside C++ (a scripting language's blittable structs) and for
   tools that only know types by ID (editors, serializers). Run-time components are plain bytes: VECS
   copies them with memcpy, never constructs or destroys them, and snapshots them like trivially copyable
   C++ components. Register them with Universe::registerRuntimeComponent, then use the *Raw functions.

   The raw functions also work for C++ component types, looked up by typeHash<T>, as long as the type's
   storage exists (registerComponents<T>() or any earlier attach). */
namespace VECS
{
	struct RuntimeComponentDesc
	{
		/*0 = derive from the name with runtimeTypeId(name).*/
		uint64_t id = 0;
		/*Human-readable, shown by debugReport. Must not be empty.*/
		std::string_view name;
		/*Bytes per component, > 0 and a multiple of alignment.*/
		uint32_t size = 0;
		/*Power of two. Component arrays are always at least VECS_COMPONENT_ALIGNMENT aligned.*/
		uint32_t alignment = 1;
		/*`size` bytes copied into components attached without data; nullptr = zero-filled. Copied on registration.*/
		const void* defaultValue = nullptr;
	};

	/*Stable ID of a run-time type name. It is the same hash as typeHash, so choose names that cannot clash with
	  C++ type names, e.g. "Managed:Game.Health" (registration fails if the ID is already used).*/
	constexpr uint64_t runtimeTypeId(std::string_view name) { return detail::fnv1a(name); }

	/*An owned copy of a registered run-time type (Universe::getRuntimeComponents, ECS::resetUniverse).*/
	struct RuntimeComponentType
	{
		uint64_t id = 0;
		std::string name;
		uint32_t size = 0;
		uint32_t alignment = 1;
		std::vector<std::byte> defaultValue; /*empty = zero-filled*/

		RuntimeComponentDesc desc() const
		{
			return { id, name, size, alignment, defaultValue.empty() ? nullptr : defaultValue.data() };
		}
	};

	/*Layout of any registered component type (C++ or run-time). Null (id == 0) if the type has no storage.*/
	struct ComponentTypeInfo
	{
		uint64_t id = 0;
		std::string_view name;
		uint32_t size = 0;
		uint32_t alignment = 0;
		bool runtime = false;

		explicit operator bool() const { return id != 0; }
	};

	/*Most components one raw query can name.*/
	inline constexpr uint32_t MAX_RAW_QUERY_COMPONENTS = 64;

	/*A type-erased query: entities that have every type in `components` and none in `exclude`.
	  Bit i of writeMask says the query writes components[i] (checked against declared system access in
	  debug builds); clear it for read-only columns.*/
	struct RawQuery
	{
		std::span<const uint64_t> components;
		std::span<const uint64_t> exclude = {};
		uint64_t writeMask = ~uint64_t(0);
	};

	/*A batch of matching entities handed to a raw query callback.
	  Column c holds components[c] of the query. When `contiguous`, entity i's component is at
	  columns[c] + i * strides[c] (a single type, or an owning group of exactly the queried types with no
	  exclusions), otherwise at columns[c] + slots[c][i] * strides[c]. component(c, i) handles both.
	  Pointers are valid only during the callback.*/
	struct RawChunk
	{
		const Entity* entities = nullptr;
		uint32_t count = 0;
		uint32_t columnCount = 0;
		void* const* columns = nullptr;
		const uint32_t* strides = nullptr;
		const uint32_t* const* slots = nullptr; /*nullptr when contiguous*/
		bool contiguous = false;

		void* component(uint32_t column, uint32_t i) const
		{
			const size_t slot = slots ? slots[column][i] : i;
			return static_cast<std::byte*>(columns[column]) + slot * strides[column];
		}
	};

	using RawChunkFunction = void (*)(void* context, const RawChunk& chunk);
}
