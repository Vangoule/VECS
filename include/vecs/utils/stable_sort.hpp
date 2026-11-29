#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace VECS::detail {

	/* A stable sort that allocates only when `scratch` must grow. std::stable_sort takes a temporary
	   buffer from the heap on every call (libstdc++), which per-frame queues cannot afford; keeping
	   the scratch vector between calls makes steady-state sorting allocation free. */
	template<typename T, typename A1, typename A2, typename Less>
	class StableSorter
	{
	public:
		StableSorter(std::vector<T, A1>& values, std::vector<T, A2>& scratch, Less less)
			: m_values(values), m_scratch(scratch), m_less(less)
		{
		}

		void sort(std::size_t lo, std::size_t hi)
		{
			if (hi - lo <= 16)
			{
				insertion(lo, hi);
				return;
			}
			const std::size_t mid = lo + (hi - lo) / 2;
			sort(lo, mid);
			sort(mid, hi);
			if (!m_less(m_values[mid], m_values[mid - 1]))
				return; // the halves are already in order
			merge(lo, mid, hi);
		}

	private:
		void insertion(std::size_t lo, std::size_t hi)
		{
			for (std::size_t i = lo + 1; i < hi; ++i)
			{
				// After every element that is not greater: equal elements keep their order.
				const auto at = std::upper_bound(m_values.begin() + lo, m_values.begin() + i, m_values[i], m_less);
				std::rotate(at, m_values.begin() + i, m_values.begin() + i + 1);
			}
		}

		void merge(std::size_t lo, std::size_t mid, std::size_t hi)
		{
			m_scratch.clear();
			std::size_t i = lo, j = mid;
			while (i < mid && j < hi)
				m_scratch.push_back(std::move(m_less(m_values[j], m_values[i]) ? m_values[j++] : m_values[i++]));
			while (i < mid)
				m_scratch.push_back(std::move(m_values[i++]));
			while (j < hi)
				m_scratch.push_back(std::move(m_values[j++]));
			std::move(m_scratch.begin(), m_scratch.end(), m_values.begin() + lo);
		}

		std::vector<T, A1>& m_values;
		std::vector<T, A2>& m_scratch;
		Less m_less;
	};

	template<typename T, typename A1, typename A2, typename Less>
	void stableSort(std::vector<T, A1>& values, std::vector<T, A2>& scratch, Less less)
	{
		if (values.size() < 2 || std::is_sorted(values.begin(), values.end(), less))
			return;
		scratch.reserve(values.size());
		StableSorter<T, A1, A2, Less>(values, scratch, less).sort(0, values.size());
		scratch.clear();
	}

}
