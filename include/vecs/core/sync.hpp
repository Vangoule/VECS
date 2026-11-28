#pragma once
#include "config.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <thread>

namespace VECS
{
	/* Minimal spin lock for very short critical sections (appending one deferred request).
	   Satisfies BasicLockable, so it works with std::lock_guard / std::scoped_lock. */
	class SpinLock
	{
	public:
		void lock() noexcept
		{
			for (uint32_t spins = 0; m_flag.test_and_set(std::memory_order_acquire); ++spins)
			{
				while (m_flag.test(std::memory_order_relaxed))
				{
					if (++spins > 64)
						std::this_thread::yield();
				}
			}
		}

		bool try_lock() noexcept { return !m_flag.test_and_set(std::memory_order_acquire); }

		void unlock() noexcept { m_flag.clear(std::memory_order_release); }

	private:
		std::atomic_flag m_flag = ATOMIC_FLAG_INIT;
	};

	/* std::allocator replacement that aligns every allocation, used for component arrays so the first
	   element of every chunk starts on a cache line and SIMD loads of the array are aligned. */
	template<typename T, size_t Alignment = (VECS_COMPONENT_ALIGNMENT > alignof(T) ? VECS_COMPONENT_ALIGNMENT : alignof(T))>
	struct AlignedAllocator
	{
		using value_type = T;
		static constexpr size_t alignment = Alignment;

		template<typename U>
		struct rebind
		{
			using other = AlignedAllocator<U, (Alignment > alignof(U) ? Alignment : alignof(U))>;
		};

		AlignedAllocator() noexcept = default;
		template<typename U, size_t A>
		AlignedAllocator(const AlignedAllocator<U, A>&) noexcept {}

		T* allocate(size_t count)
		{
			return static_cast<T*>(::operator new(count * sizeof(T), std::align_val_t(Alignment)));
		}

		void deallocate(T* pointer, size_t) noexcept
		{
			::operator delete(pointer, std::align_val_t(Alignment));
		}

		template<typename U, size_t A>
		bool operator==(const AlignedAllocator<U, A>&) const noexcept { return true; }
	};
}
