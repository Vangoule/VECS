#pragma once
#include "../core/config.hpp"
#include "../core/snapshot.hpp"
#include "entity.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace VECS
{
	/* Allocates entity IDs. All operations are O(1); memory is 12 bytes per entity index ever used
	   (+4 per freed index waiting for reuse), and freed indices are recycled (most recently freed first). */
	class EntityManager
	{
	public:
		/*Returns a new live entity, or NULL_ENTITY if the index limit (see setIndexLimit) is reached.*/
		Entity create()
		{
			uint32_t index;
			if (!m_free.empty())
			{
				index = m_free.back();
				m_free.pop_back();
			}
			else
			{
				index = static_cast<uint32_t>(m_generations.size());
				if (index >= m_indexLimit)
					return NULL_ENTITY;
				m_generations.push_back(1);
				m_alivePosition.push_back(NOT_ALIVE);
			}

			m_alivePosition[index] = static_cast<uint32_t>(m_alive.size());
			m_alive.push_back(index);
			return Entity{ index, m_generations[index] };
		}

		/*Frees an entity, returns false if it was not alive. Existing copies of the Entity become invalid.*/
		bool destroy(Entity ent)
		{
			if (!isAlive(ent))
				return false;

			/*Swap-remove from the dense alive list.*/
			uint32_t position = m_alivePosition[ent.index];
			const uint32_t last = m_alive.back();
			m_alive[position] = last;
			m_alivePosition[last] = position;
			m_alive.pop_back();

			m_alivePosition[ent.index] = NOT_ALIVE;
			/*Generation 0 is null: a wrapping counter skips it.*/
			if (++m_generations[ent.index] == 0)
				m_generations[ent.index] = 1;
			m_free.push_back(ent.index);
			return true;
		}

		bool isAlive(Entity ent) const
		{
			return ent.index < m_generations.size()
				&& m_alivePosition[ent.index] != NOT_ALIVE
				&& m_generations[ent.index] == ent.generation;
		}

		/*Returns the number of live entities.*/
		uint32_t getNumEntities() const { return static_cast<uint32_t>(m_alive.size()); }

		/*The i-th live entity (0 <= i < getNumEntities()), in no particular order.*/
		Entity aliveAt(uint32_t i) const
		{
			const uint32_t index = m_alive[i];
			return Entity{ index, m_generations[index] };
		}

		/*Preallocates every table for `count` entity indices, so creating and destroying up to that many
		  entities never allocates.*/
		void reserve(size_t count)
		{
			m_generations.reserve(count);
			m_alivePosition.reserve(count);
			m_alive.reserve(count);
			m_free.reserve(count);
		}

		/*Caps the number of distinct entity indices; create() returns NULL_ENTITY beyond it.*/
		void setIndexLimit(uint32_t limit) { m_indexLimit = limit; }
		uint32_t getIndexLimit() const { return m_indexLimit; }

		size_t memoryUsage() const
		{
			return (m_generations.capacity() + m_alivePosition.capacity() + m_alive.capacity() + m_free.capacity()) * sizeof(uint32_t);
		}

		/*Number of distinct entity indices ever created.*/
		uint32_t getIndexCount() const { return static_cast<uint32_t>(m_generations.size()); }

		/*The generation of every index and the free-index stack (state hashing).*/
		std::span<const uint32_t> generations() const { return m_generations; }
		std::span<const uint32_t> freeIndices() const { return m_free; }

		size_t capacity() const { return m_generations.capacity(); }

		void writeSnapshot(ByteWriter& writer) const
		{
			writer.array(m_generations);
			writer.array(m_alivePosition);
			writer.array(m_alive);
			writer.array(m_free);
		}

		/*apply == false only validates against the index limit (and capacity when allowGrow is false).*/
		bool readSnapshot(ByteReader& reader, bool apply, bool allowGrow)
		{
			if (!apply)
			{
				uint64_t indices = 0;
				if (!reader.arrayCount(indices, sizeof(uint32_t)) || indices > m_indexLimit || (!allowGrow && indices > m_generations.capacity()))
					return false;
				for (int table = 0; table < 4; ++table)
				{
					uint64_t count = indices;
					if (table > 0 && (!reader.arrayCount(count, sizeof(uint32_t)) || count > indices))
						return false;
					if (!reader.skip(static_cast<size_t>(count) * sizeof(uint32_t)))
						return false;
				}
				return true;
			}
			return reader.array(m_generations, allowGrow) && reader.array(m_alivePosition, allowGrow)
				&& reader.array(m_alive, allowGrow) && reader.array(m_free, allowGrow);
		}

	private:
		static constexpr uint32_t NOT_ALIVE = UINT32_MAX;

		std::vector<uint32_t> m_generations;   /*index -> current generation*/
		std::vector<uint32_t> m_alivePosition; /*index -> position in m_alive, or NOT_ALIVE*/
		std::vector<uint32_t> m_alive;         /*dense list of live indices for iteration*/
		std::vector<uint32_t> m_free;          /*recycled indices*/
		uint32_t m_indexLimit = Entity::INVALID_INDEX;
	};
}
