#pragma once
#include "../component/component.hpp"
#include "../core/config.hpp"
#include "../core/type_id.hpp"

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <vector>

namespace VECS
{
	/*What a system touches, declared in System::declareAccess. The SystemManager runs consecutive systems whose
	  declarations do not conflict at the same time on the thread pool:
	    - two systems conflict if one writes a type the other reads or writes,
	    - an exclusive system conflicts with everything (and is the default when nothing is declared).
	  Resources (Universe::getResource) are declared like components: reads<Time>() / writes<Score>().
	  In debug builds (VECS_DEBUG_CHECKS) queries made by a system are checked against its declaration.*/
	class SystemAccess
	{
	public:
		/*Read-only access. Query these types as `const T` (eachEntity<const Velocity>).*/
		template<typename... Ts>
		SystemAccess& reads()
		{
			m_declared = true;
			(add(m_reads, typeHash<std::remove_const_t<Ts>>), ...);
			return *this;
		}

		/*Read-write access.*/
		template<typename... Ts>
		SystemAccess& writes()
		{
			m_declared = true;
			(add(m_writes, typeHash<std::remove_const_t<Ts>>), ...);
			return *this;
		}

		/*Touches no shared ECS data (e.g. only queues events); can run alongside anything.*/
		SystemAccess& none()
		{
			m_declared = true;
			return *this;
		}

		/*Runs alone on the main thread: may create/destroy entities and attach/detach immediately.*/
		SystemAccess& exclusive()
		{
			m_declared = true;
			m_exclusive = true;
			return *this;
		}

		bool isExclusive() const { return m_exclusive || !m_declared; }

		bool canRead(uint64_t type) const { return isExclusive() || contains(m_reads, type) || contains(m_writes, type); }
		bool canWrite(uint64_t type) const { return isExclusive() || contains(m_writes, type); }

		bool conflictsWith(const SystemAccess& other) const
		{
			if (isExclusive() || other.isExclusive())
				return true;
			for (uint64_t w : m_writes)
				if (contains(other.m_writes, w) || contains(other.m_reads, w))
					return true;
			for (uint64_t w : other.m_writes)
				if (contains(m_reads, w))
					return true;
			return false;
		}

		void reset() { *this = SystemAccess{}; }

	private:
		static void add(std::vector<uint64_t>& list, uint64_t type)
		{
			if (!contains(list, type))
				list.push_back(type);
		}

		static bool contains(const std::vector<uint64_t>& list, uint64_t type)
		{
			return std::find(list.begin(), list.end(), type) != list.end();
		}

		std::vector<uint64_t> m_reads;
		std::vector<uint64_t> m_writes;
		bool m_exclusive = false;
		bool m_declared = false;
	};

	namespace detail
	{
		/*The access declaration of the system running on this thread (debug checks only).*/
		inline thread_local const SystemAccess* t_currentAccess = nullptr;

		struct AccessScope
		{
			explicit AccessScope(const SystemAccess* access) : previous(t_currentAccess) { t_currentAccess = access; }
			~AccessScope() { t_currentAccess = previous; }
			AccessScope(const AccessScope&) = delete;
			AccessScope& operator=(const AccessScope&) = delete;
			const SystemAccess* previous;
		};

		template<typename T>
		inline void checkAccess()
		{
#if VECS_DEBUG_CHECKS
			if (const SystemAccess* access = t_currentAccess)
			{
				if constexpr (std::is_const_v<T>)
					VECS_ASSERT(access->canRead(typeHash<T>), "System reads a type it did not declare in declareAccess (reads<T>/writes<T>)");
				else
					VECS_ASSERT(access->canWrite(typeHash<T>), "System writes a type it did not declare in declareAccess (use writes<T>, or query const T)");
			}
#endif
		}
	}
}
