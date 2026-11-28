#pragma once
#include <concepts>
#include <type_traits>

namespace VECS
{
	/*Empty, non-virtual tag base for components. Deriving from it costs no memory (empty base optimisation)
	  and keeps components trivially copyable when their members are. Components are plain data;
	  all behaviour lives in systems.*/
	struct Component
	{
	};

	/*Opt-out for strict mode (VECS_REQUIRE_TRIVIAL_COMPONENTS): specialise to true for a component that
	  deliberately owns resources, e.g.
	      template<> inline constexpr bool allowNonTrivialComponent<NameComponent> = true;
	  Has no effect when strict mode is off.*/
	template<typename T>
	inline constexpr bool allowNonTrivialComponent = false;

	/*A trivially copyable component is moved, swapped and relocated with plain memory copies and owns no
	  heap memory, which keeps storage operations and iteration as fast as possible. Constructors and default
	  member initialisers are fine; virtual functions and members such as std::string, std::vector or
	  std::unique_ptr are not.*/
	template<typename T>
	concept isTrivialComponent = std::is_trivially_copyable_v<T>;

	namespace detail
	{
		/*Define VECS_REQUIRE_TRIVIAL_COMPONENTS project-wide (compiler flag, e.g. /DVECS_REQUIRE_TRIVIAL_COMPONENTS
		  or a CMake/vcxproj preprocessor definition), not in individual files: every translation unit must agree.*/
#ifdef VECS_REQUIRE_TRIVIAL_COMPONENTS
		inline constexpr bool requireTrivialComponents = true;
#else
		inline constexpr bool requireTrivialComponents = false;
#endif

		template<typename T>
		concept meetsTrivialityPolicy = !requireTrivialComponents || isTrivialComponent<T> || allowNonTrivialComponent<T>;
	}

	/*A component must opt in by deriving from Component and be movable so it can live in packed storage.
	  With VECS_REQUIRE_TRIVIAL_COMPONENTS it must also be trivially copyable (or explicitly opted out).*/
	template<typename T>
	concept isComponentType = std::derived_from<T, Component>
		&& std::is_object_v<T>
		&& !std::is_const_v<T>
		&& std::movable<T>
		&& detail::meetsTrivialityPolicy<T>;

	/*A component type as used in a query: `T` for read-write access or `const T` for read-only access,
	  e.g. eachEntity<Position, const Velocity>. Read-only access is enforced by the compiler (callbacks
	  receive const T&) and lets the scheduler run systems that only read a type in parallel.*/
	template<typename T>
	concept isQueryType = isComponentType<std::remove_const_t<T>>;

	/*Excludes entities that have any of the listed components from a query:
	  universe.eachEntity<Position, Velocity>(VECS::exclude<Frozen>, [](Position&, const Velocity&) {});*/
	template<isComponentType... ComponentTypes>
	struct Exclude
	{
	};

	template<isComponentType... ComponentTypes>
	inline constexpr Exclude<ComponentTypes...> exclude{};
}
