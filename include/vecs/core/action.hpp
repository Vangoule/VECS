#pragma once
#include "config.hpp"

#include <concepts>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

/*Bytes of captured state an Action stores without a heap allocation. A deferred attach captures
  `this` + Entity (16 bytes) + the component, so the default allows components up to 40 bytes.*/
#ifndef VECS_ACTION_INLINE_SIZE
#define VECS_ACTION_INLINE_SIZE 56
#endif

namespace VECS
{
	/*A deferred operation: a move-only type-erased void() callable.
	  Callables up to INLINE_SIZE bytes (e.g. a lambda capturing `this`, an Entity and a small component)
	  are stored inline with no heap allocation; larger ones fall back to the heap.
	  Unlike std::function it accepts move-only captures, so move-only components can be attached deferred.*/
	class Action
	{
	public:
		static constexpr size_t INLINE_SIZE = VECS_ACTION_INLINE_SIZE;

		/*True if a callable of this type is stored inline (constructing the Action will not allocate).*/
		template<typename Function>
		static constexpr bool storesInline = sizeof(std::decay_t<Function>) <= INLINE_SIZE
			&& alignof(std::decay_t<Function>) <= alignof(std::max_align_t)
			&& std::is_nothrow_move_constructible_v<std::decay_t<Function>>;

		template<typename Function>
			requires (!std::same_as<std::remove_cvref_t<Function>, Action>) && std::invocable<std::decay_t<Function>&>
		Action(Function&& func)
		{
			using Fn = std::decay_t<Function>;
			if constexpr (storesInline<Fn>)
			{
				::new (static_cast<void*>(m_storage.buffer)) Fn(std::forward<Function>(func));
				m_ops = &inlineOps<Fn>;
			}
			else
			{
				m_storage.heap = new Fn(std::forward<Function>(func));
				m_ops = &heapOps<Fn>;
			}
		}

		/*An empty action (calling it asserts).*/
		Action() noexcept {}

		Action(Action&& other) noexcept : m_ops(other.m_ops)
		{
			if (m_ops)
			{
				m_ops->relocate(m_storage, other.m_storage);
				other.m_ops = nullptr;
			}
		}

		Action& operator=(Action&& other) noexcept
		{
			if (this != &other)
			{
				reset();
				m_ops = other.m_ops;
				if (m_ops)
				{
					m_ops->relocate(m_storage, other.m_storage);
					other.m_ops = nullptr;
				}
			}
			return *this;
		}

		Action(const Action&) = delete;
		Action& operator=(const Action&) = delete;

		~Action() { reset(); }

		void call()
		{
			VECS_ASSERT(m_ops != nullptr, "Calling an empty Action");
			m_ops->invoke(m_storage);
		}

		void operator()() { call(); }

		explicit operator bool() const { return m_ops != nullptr; }

	private:
		union Storage
		{
			alignas(std::max_align_t) std::byte buffer[INLINE_SIZE];
			void* heap;
		};

		struct Ops
		{
			using Invoke = void (*)(Storage&);
			using Relocate = void (*)(Storage&, Storage&) noexcept;
			using Destroy = void (*)(Storage&) noexcept;

			constexpr Ops(Invoke i, Relocate r, Destroy d) : invoke(i), relocate(r), destroy(d) {}

			void (*invoke)(Storage&);
			void (*relocate)(Storage& dst, Storage& src) noexcept;
			void (*destroy)(Storage&) noexcept;
		};

		template<typename Fn>
		static Fn* inlinePtr(Storage& s) { return std::launder(reinterpret_cast<Fn*>(s.buffer)); }

		template<typename Fn>
		static void inlineInvoke(Storage& s) { (*inlinePtr<Fn>(s))(); }

		template<typename Fn>
		static void inlineRelocate(Storage& dst, Storage& src) noexcept
		{
			Fn* from = inlinePtr<Fn>(src);
			::new (static_cast<void*>(dst.buffer)) Fn(std::move(*from));
			from->~Fn();
		}

		template<typename Fn>
		static void inlineDestroy(Storage& s) noexcept { inlinePtr<Fn>(s)->~Fn(); }

		template<typename Fn>
		static void heapInvoke(Storage& s) { (*static_cast<Fn*>(s.heap))(); }

		static void heapRelocate(Storage& dst, Storage& src) noexcept
		{
			dst.heap = src.heap;
			src.heap = nullptr;
		}

		template<typename Fn>
		static void heapDestroy(Storage& s) noexcept { delete static_cast<Fn*>(s.heap); }

		template<typename Fn>
		static constexpr Ops inlineOps{ &inlineInvoke<Fn>, &inlineRelocate<Fn>, &inlineDestroy<Fn> };

		template<typename Fn>
		static constexpr Ops heapOps{ &heapInvoke<Fn>, &heapRelocate, &heapDestroy<Fn> };

		void reset() noexcept
		{
			if (m_ops)
			{
				m_ops->destroy(m_storage);
				m_ops = nullptr;
			}
		}

		Storage m_storage;
		const Ops* m_ops = nullptr;
	};
}
