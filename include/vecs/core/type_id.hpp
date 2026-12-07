#pragma once
#include "config.hpp"

#include <cstdint>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace VECS
{
	namespace detail
	{
		template<typename T>
		constexpr std::string_view rawTypeName()
		{
#if defined(_MSC_VER) && !defined(__clang__)
			return __FUNCSIG__;
#else
			return __PRETTY_FUNCTION__;
#endif
		}

		/* Locate the type inside the compiler's function signature string by probing a known type. */
		inline constexpr std::string_view probeName = rawTypeName<void>();
		inline constexpr size_t probePrefix = probeName.find("void");
		inline constexpr size_t probeSuffix = probeName.size() - probePrefix - 4;

		constexpr std::string_view stripKeyword(std::string_view name)
		{
			for (std::string_view keyword : { std::string_view("struct "), std::string_view("class "), std::string_view("enum "), std::string_view("union ") })
				if (name.substr(0, keyword.size()) == keyword)
					return name.substr(keyword.size());
			return name;
		}

		constexpr uint64_t fnv1a(std::string_view text)
		{
			uint64_t hash = 14695981039346656037ull;
			for (char c : text)
			{
				hash ^= static_cast<unsigned char>(c);
				hash *= 1099511628211ull;
			}
			return hash == 0 ? 1 : hash; /*0 is reserved for empty map slots*/
		}

		/*A second, independent hash of a name (FNV-1a from another basis, in reverse): two names whose
		  fnv1a collide almost never collide here too, so comparing it detects a type-hash collision
		  with one integer compare instead of a string compare.*/
		constexpr uint64_t nameCheck(std::string_view text)
		{
			uint64_t hash = 0x84222325cbf29ce4ull;
			for (size_t i = text.size(); i-- > 0;)
			{
				hash ^= static_cast<unsigned char>(text[i]);
				hash *= 1099511628211ull;
			}
			return hash;
		}

		template<typename... Ts>
		inline constexpr bool areUnique = true;

		template<typename T, typename... Ts>
		inline constexpr bool areUnique<T, Ts...> = (!std::is_same_v<T, Ts> && ...) && areUnique<Ts...>;
	}

	/* Human-readable name of T, e.g. "Position" or "game::Health". Computed at compile time. */
	template<typename T>
	constexpr std::string_view typeName()
	{
		constexpr std::string_view raw = detail::rawTypeName<T>();
		return detail::stripKeyword(raw.substr(detail::probePrefix, raw.size() - detail::probePrefix - detail::probeSuffix));
	}

	/* Stable 64-bit identifier of T derived from its name at compile time. Unlike a runtime counter it is the
	   same in every DLL/shared library, so universes can be shared across module boundaries.
	   Note: two different types with the same fully qualified name (e.g. identical names in anonymous
	   namespaces of different files) collide; debug builds detect this and assert. */
	template<typename T>
	inline constexpr uint64_t typeHash = detail::fnv1a(typeName<std::remove_cv_t<T>>());

	/* detail::nameCheck of T's name: storages keep it, so debug checks find a typeHash collision cheaply. */
	template<typename T>
	inline constexpr uint64_t typeNameCheck = detail::nameCheck(typeName<std::remove_cv_t<T>>());

	namespace detail
	{
		/* Small open-addressing hash map keyed by typeHash. Lookups are a mask and usually one compare.
		   Values must be default constructible (empty) and movable, e.g. std::unique_ptr. */
		template<typename Value>
		class TypeMap
		{
		public:
			Value* find(uint64_t key)
			{
				if (m_slots.empty())
					return nullptr;
				const size_t mask = m_slots.size() - 1;
				for (size_t i = mix(key) & mask;; i = (i + 1) & mask)
				{
					if (m_slots[i].key == key)
						return &m_slots[i].value;
					if (m_slots[i].key == 0)
						return nullptr;
				}
			}

			const Value* find(uint64_t key) const { return const_cast<TypeMap*>(this)->find(key); }

			/* Returns the value for key, inserting an empty one if needed. */
			Value& operator[](uint64_t key)
			{
				if (Value* existing = find(key))
					return *existing;
				if ((m_count + 1) * 2 > m_slots.size())
					rehash(m_slots.empty() ? 16 : m_slots.size() * 2);
				Value& slot = insertNew(key);
				++m_count;
				return slot;
			}

			template<typename Function>
			void forEach(Function&& func)
			{
				for (auto& slot : m_slots)
					if (slot.key != 0)
						func(slot.key, slot.value);
			}

			template<typename Function>
			void forEach(Function&& func) const
			{
				for (const auto& slot : m_slots)
					if (slot.key != 0)
						func(slot.key, slot.value);
			}

			size_t size() const { return m_count; }
			size_t memoryUsage() const { return m_slots.capacity() * sizeof(Slot); }

		private:
			struct Slot
			{
				uint64_t key = 0;
				Value value{};
			};

			static size_t mix(uint64_t key) { return static_cast<size_t>(key ^ (key >> 29) ^ (key >> 47)); }

			Value& insertNew(uint64_t key)
			{
				const size_t mask = m_slots.size() - 1;
				size_t i = mix(key) & mask;
				while (m_slots[i].key != 0)
					i = (i + 1) & mask;
				m_slots[i].key = key;
				return m_slots[i].value;
			}

			void rehash(size_t capacity)
			{
				std::vector<Slot> old = std::move(m_slots);
				m_slots = std::vector<Slot>(capacity);
				for (auto& slot : old)
					if (slot.key != 0)
						insertNew(slot.key) = std::move(slot.value);
			}

			std::vector<Slot> m_slots;
			size_t m_count = 0;
		};
	}
}
