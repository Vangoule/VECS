#include "vecs/core/universe.hpp"

#include <cstdio>

namespace VECS
{
	namespace
	{
		constexpr uint32_t SNAPSHOT_MAGIC = 0x53434556; /*"VECS"*/
		constexpr uint32_t SNAPSHOT_VERSION = 1;

		struct SnapshotHeader
		{
			uint32_t magic = SNAPSHOT_MAGIC;
			uint32_t version = SNAPSHOT_VERSION;
			uint32_t pointerSize = sizeof(void*);
			uint32_t entitySize = sizeof(Entity);
		};
	}

	Universe::Universe(EventManager& eventManager, const UniverseConfig& config)
		: m_eventManager(eventManager), m_config(config), m_componentManager(eventManager)
	{
		const Capacity initial = m_config.reserve;
		m_config.reserve = {};
		if (isFixed())
			m_entityManager.setIndexLimit(0);
		reserve(initial);
	}

	void Universe::reserve(Capacity capacity)
	{
		assertImmediateAllowed();
		if (capacity.entities > m_config.reserve.entities)
		{
			m_config.reserve.entities = capacity.entities;
			m_entityManager.reserve(capacity.entities);
			m_componentManager.reservePages(capacity.entities);
			if (isFixed())
				m_entityManager.setIndexLimit(capacity.entities);
		}
		if (capacity.actions > m_config.reserve.actions)
		{
			m_config.reserve.actions = capacity.actions;
			m_actionQueue.reserve(capacity.actions);
			m_componentManager.reservePending(capacity.actions);
			std::lock_guard lock(m_destroyLock);
			m_destroyQueue.reserve(capacity.actions);
		}
	}

	void Universe::applyReservations(const std::vector<ComponentReservation>& reservations)
	{
		for (const auto& r : reservations)
			r.apply(*this, r.count);
	}

	size_t Universe::memoryUsage() const
	{
		return m_entityManager.memoryUsage() + m_componentManager.memoryUsage() + m_actionQueue.memoryUsage()
			+ m_destroyQueue.capacity() * sizeof(Entity);
	}

	size_t Universe::pendingCount() const
	{
		size_t destroys;
		{
			std::lock_guard lock(m_destroyLock);
			destroys = m_destroyQueue.size();
		}
		return m_componentManager.pendingCount() + m_actionQueue.size() + destroys;
	}

	void Universe::reportOverflow(const char* what)
	{
		m_overflowCount.fetch_add(1, std::memory_order_relaxed);
		if (m_config.assertOnOverflow)
			VECS_ASSERT(false, what);
		(void)what;
	}

	void Universe::tick()
	{
		assertImmediateAllowed();

		/*1. Typed component requests, per type in request order.*/
		const StoragePolicy policy{ isFixed(), &Universe::overflowThunk, this };
		m_componentManager.applyPending(m_entityManager, policy);

		/*2. Generic deferred actions.*/
		m_actionQueue.processActions();

		/*3. Entity destruction last, so requests made in the same frame for a dying entity are harmless.*/
		size_t count;
		{
			std::lock_guard lock(m_destroyLock);
			count = m_destroyQueue.size();
		}
		if (count == 0)
			return;
		size_t processed = 0;
		struct Cleanup
		{
			Universe& u;
			size_t& processed;
			~Cleanup()
			{
				std::lock_guard lock(u.m_destroyLock);
				u.m_destroyQueue.erase(u.m_destroyQueue.begin(), u.m_destroyQueue.begin() + static_cast<std::ptrdiff_t>(processed));
			}
		} cleanup{ *this, processed };
		while (processed < count)
		{
			Entity ent;
			{
				std::lock_guard lock(m_destroyLock);
				ent = m_destroyQueue[processed];
			}
			++processed;
			destroyEntityNow(ent);
		}
	}

	void Universe::shrinkToFit()
	{
		assertImmediateAllowed();
		if (isFixed())
			return;
		m_componentManager.shrinkToFit();
		m_actionQueue.shrinkToFit();
		std::lock_guard lock(m_destroyLock);
		m_destroyQueue.shrink_to_fit();
	}

	Entity Universe::createEntity()
	{
		assertImmediateAllowed();
		Entity ent = m_entityManager.create();
		if (ent.isNull())
		{
			reportOverflow("VECS: entity capacity reached");
			return NULL_ENTITY;
		}

		if (m_eventManager.hasListeners<Events::EntityCreated>())
		{
			Events::EntityCreated e;
			e.entity = ent;
			m_eventManager.emitEvent(e);
		}
		return ent;
	}

	uint32_t Universe::createEntities(std::span<Entity> out)
	{
		assertImmediateAllowed();
		uint32_t created = 0;
		for (Entity& slot : out)
		{
			slot = m_entityManager.create();
			if (slot.isNull())
			{
				reportOverflow("VECS: entity capacity reached");
				break;
			}
			++created;
		}
		if (created > 0 && m_eventManager.hasListeners<Events::EntityCreated>())
		{
			for (uint32_t i = 0; i < created; ++i)
			{
				Events::EntityCreated e;
				e.entity = out[i];
				m_eventManager.emitEvent(e);
			}
		}
		return created;
	}

	bool Universe::destroyEntity(Entity ent)
	{
		if (!isValidEntity(ent))
			return false;
		std::lock_guard lock(m_destroyLock);
		if (isFixed() && m_destroyQueue.size() >= m_destroyQueue.capacity())
		{
			reportOverflow("VECS: deferred destroy queue is at its reserved capacity (GrowthPolicy::Fixed)");
			return false;
		}
		m_destroyQueue.push_back(ent);
		return true;
	}

	bool Universe::destroyEntityNow(Entity ent)
	{
		assertImmediateAllowed();
		if (!isValidEntity(ent))
			return false;

		/*Listeners see the entity with all of its components still attached.*/
		if (m_eventManager.hasListeners<Events::EntityRemoved>())
		{
			Events::EntityRemoved e;
			e.entity = ent;
			m_eventManager.emitEvent(e);
		}

		m_componentManager.detachAll(ent);
		return m_entityManager.destroy(ent);
	}

	bool Universe::saveSnapshot(Snapshot& snapshot) const
	{
		if (pendingCount() != 0 || !m_componentManager.canSnapshot())
			return false;
		snapshot.clear();
		ByteWriter writer(snapshot);
		writer.value(SnapshotHeader{});
		m_entityManager.writeSnapshot(writer);
		m_componentManager.writeSnapshot(writer);
		m_resources.write(writer);
		return true;
	}

	bool Universe::loadSnapshot(const Snapshot& snapshot)
	{
		assertImmediateAllowed();
		if (pendingCount() != 0)
			return false;
		const bool allowGrow = !isFixed();

		auto pass = [&](bool apply) {
			ByteReader reader(snapshot.bytes());
			SnapshotHeader header, expected;
			if (!reader.value(header) || header.magic != expected.magic || header.version != expected.version
				|| header.pointerSize != expected.pointerSize || header.entitySize != expected.entitySize)
				return false;
			return m_entityManager.readSnapshot(reader, apply, allowGrow)
				&& m_componentManager.readSnapshot(reader, apply, allowGrow)
				&& m_resources.read(reader, apply)
				&& reader.atEnd();
		};

		/*Validate everything first so a bad snapshot never leaves the universe half loaded.*/
		if (!pass(false))
			return false;
		const bool applied = pass(true);
		VECS_ASSERT(applied, "Snapshot validated but failed to apply");
		return applied;
	}

	std::string Universe::debugReport() const
	{
		std::string out;
		char line[256];
		auto kb = [](size_t bytes) { return static_cast<double>(bytes) / 1024.0; };

		std::snprintf(line, sizeof(line), "VECS universe (%s)\n", isFixed() ? "fixed capacity" : "growable");
		out += line;
		std::snprintf(line, sizeof(line), "  entities   %u alive, %u indices, capacity %zu, %.1f KB\n",
			m_entityManager.getNumEntities(), m_entityManager.getIndexCount(), m_entityManager.capacity(), kb(m_entityManager.memoryUsage()));
		out += line;
		std::snprintf(line, sizeof(line), "  %-32s %10s %10s %8s %10s %6s\n", "component", "count", "capacity", "pending", "KB", "group");
		out += line;
		for (const SparseSet* storage : m_componentManager.storages())
		{
			const std::string_view name = storage->typeName();
			std::snprintf(line, sizeof(line), "  %-32.*s %10u %10zu %8zu %10.1f %6s\n",
				static_cast<int>(std::min<size_t>(name.size(), 32)), name.data(), storage->size(), storage->capacity(),
				storage->pendingCount(), kb(storage->memoryUsage()), storage->group() ? "yes" : "");
			out += line;
		}
		size_t destroys;
		{
			std::lock_guard lock(m_destroyLock);
			destroys = m_destroyQueue.size();
		}
		std::snprintf(line, sizeof(line), "  deferred   %zu actions (capacity %zu), %zu destroys, %zu queued events\n",
			m_actionQueue.size(), m_actionQueue.capacity(), destroys, m_eventManager.queuedCount());
		out += line;
		std::snprintf(line, sizeof(line), "  resources  %zu\n", m_resources.count());
		out += line;
		std::snprintf(line, sizeof(line), "  overflows  %u\n", getOverflowCount());
		out += line;
		std::snprintf(line, sizeof(line), "  memory     %.1f KB total\n", kb(memoryUsage()));
		out += line;
		return out;
	}
}
