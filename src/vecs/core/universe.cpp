#include "vecs/core/universe.hpp"

#include <cstdio>
#include <optional>

namespace VECS
{
	namespace
	{
		constexpr uint32_t SNAPSHOT_MAGIC = 0x53434556; /*"VECS"*/
		constexpr uint32_t SNAPSHOT_VERSION = 2; /*2: component size stored per type*/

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
		{
			if (r.apply)
				r.apply(*this, r.count);
			else
				reserveComponentsRaw(r.typeId, r.count);
		}
	}

	/* ---------------- Run-time component types and raw access ---------------- */

	uint64_t Universe::registerRuntimeComponent(const RuntimeComponentDesc& desc)
	{
		assertImmediateAllowed();
		SparseSet* storage = m_componentManager.registerRuntimeComponent(desc);
		if (!storage)
			return 0;
		storage->reservePending(m_config.reserve.actions);
		return storage->typeId();
	}

	std::vector<RuntimeComponentType> Universe::getRuntimeComponents() const
	{
		std::vector<RuntimeComponentType> types;
		for (const SparseSet* storage : m_componentManager.storages())
			if (const RuntimeComponentType* type = storage->runtimeType())
				types.push_back(*type);
		return types;
	}

	ComponentTypeInfo Universe::getComponentTypeInfo(uint64_t typeId) const
	{
		const SparseSet* storage = m_componentManager.findStorage(typeId);
		if (!storage)
			return {};
		return { storage->typeId(), storage->typeName(), storage->componentSize(), storage->componentAlignment(), storage->runtimeType() != nullptr };
	}

	void* Universe::attachComponentRawNow(Entity ent, uint64_t typeId, const void* data)
	{
		assertImmediateAllowed();
		if (!isValidEntity(ent))
			return nullptr;
		SparseSet* storage = m_componentManager.findStorage(typeId);
		if (!storage)
			return nullptr;
		if (isFixed())
		{
			if (storage->contains(ent))
				return nullptr;
			if (!storage->canEmplaceWithoutAllocating(ent))
			{
				reportOverflow("VECS: component storage is at its reserved capacity (GrowthPolicy::Fixed)");
				return nullptr;
			}
		}
		return storage->emplaceRaw(m_componentManager, ent, data);
	}

	bool Universe::attachComponentRaw(Entity ent, uint64_t typeId, const void* data)
	{
		if (!isValidEntity(ent))
			return false;
		SparseSet* storage = m_componentManager.findStorage(typeId);
		if (!storage)
			return false;
		if (!storage->queueAttachRaw(ent, data, isFixed()))
		{
			reportOverflow("VECS: deferred request buffer is at its reserved capacity (GrowthPolicy::Fixed)");
			return false;
		}
		return true;
	}

	bool Universe::detachComponentRawNow(Entity ent, uint64_t typeId)
	{
		assertImmediateAllowed();
		return isValidEntity(ent) && m_componentManager.detachRaw(ent, typeId);
	}

	bool Universe::detachComponentRaw(Entity ent, uint64_t typeId)
	{
		if (!isValidEntity(ent))
			return false;
		SparseSet* storage = m_componentManager.findStorage(typeId);
		if (!storage)
			return true; /*nothing of this type exists, so there is nothing to detach*/
		if (!storage->queueDetachRaw(ent, isFixed()))
		{
			reportOverflow("VECS: deferred request buffer is at its reserved capacity (GrowthPolicy::Fixed)");
			return false;
		}
		return true;
	}

	bool Universe::hasComponentRaw(Entity ent, uint64_t typeId) const
	{
		const SparseSet* storage = m_componentManager.findStorage(typeId);
		return storage && storage->contains(ent);
	}

	void* Universe::getComponentRaw(Entity ent, uint64_t typeId)
	{
		detail::checkAccessRaw(typeId, true);
		SparseSet* storage = m_componentManager.findStorage(typeId);
		return storage ? storage->getRaw(ent) : nullptr;
	}

	const void* Universe::readComponentRaw(Entity ent, uint64_t typeId)
	{
		detail::checkAccessRaw(typeId, false);
		const SparseSet* storage = m_componentManager.findStorage(typeId);
		return storage ? storage->getRaw(ent) : nullptr;
	}

	bool Universe::reserveComponentsRaw(uint64_t typeId, uint32_t count)
	{
		assertImmediateAllowed();
		SparseSet* storage = m_componentManager.findStorage(typeId);
		if (!storage)
			return false;
		storage->reserveComponents(count);
		storage->reservePages(m_config.reserve.entities > 0 ? m_config.reserve.entities : count);
		storage->reservePending(m_config.reserve.actions);
		for (auto& r : m_componentReservations)
		{
			if (r.typeId == typeId)
			{
				r.count = std::max(r.count, count);
				return true;
			}
		}
		m_componentReservations.push_back({ typeId, count, nullptr });
		return true;
	}

	Group* Universe::groupRaw(std::span<const uint64_t> typeIds)
	{
		assertImmediateAllowed();
		if (typeIds.size() < 2 || typeIds.size() > MAX_RAW_QUERY_COMPONENTS)
			return nullptr;
		SparseSet* owned[MAX_RAW_QUERY_COMPONENTS];
		for (size_t i = 0; i < typeIds.size(); ++i)
		{
			owned[i] = m_componentManager.findStorage(typeIds[i]);
			if (!owned[i])
				return nullptr;
		}
		return m_componentManager.group(std::span<SparseSet* const>(owned, typeIds.size()));
	}

	bool Universe::eachChunkRaw(const RawQuery& query, RawChunkFunction func, void* context, uint32_t chunkSize)
	{
		const size_t columnCount = query.components.size();
		if (columnCount == 0 || columnCount > MAX_RAW_QUERY_COMPONENTS || query.exclude.size() > MAX_RAW_QUERY_COMPONENTS || !func)
			return false;
		const uint32_t n = static_cast<uint32_t>(columnCount);

		SparseSet* sets[MAX_RAW_QUERY_COMPONENTS];
		uint32_t strides[MAX_RAW_QUERY_COMPONENTS];
		void* columns[MAX_RAW_QUERY_COMPONENTS];
		for (uint32_t c = 0; c < n; ++c)
		{
			detail::checkAccessRaw(query.components[c], ((query.writeMask >> c) & 1) != 0);
			sets[c] = m_componentManager.findStorage(query.components[c]);
			if (!sets[c])
				return true; /*nothing of this type exists: zero chunks*/
			strides[c] = sets[c]->componentSize();
		}
		const SparseSet* excluded[MAX_RAW_QUERY_COMPONENTS];
		uint32_t excludedCount = 0;
		for (const uint64_t id : query.exclude)
			if (const SparseSet* s = m_componentManager.findStorage(id))
				excluded[excludedCount++] = s;

		const SparseSet* driver = sets[0];
		for (uint32_t c = 1; c < n; ++c)
			if (sets[c]->size() < driver->size())
				driver = sets[c];

		/*Contiguous when every visited slot lines up: one type, or an owning group of exactly these types.*/
		bool contiguous = excludedCount == 0 && n == 1;
		uint32_t count = driver->size();
		if (n > 1 && excludedCount == 0)
		{
			const Group* group = sets[0]->group();
			bool allOwned = group != nullptr;
			for (uint32_t c = 1; c < n && allOwned; ++c)
				allOwned = sets[c]->group() == group;
			if (allOwned && group->owned().size() == n)
			{
				contiguous = true;
				count = group->size();
			}
		}
		if (count == 0)
			return true;

		std::optional<SparseSet::IterationGuard> guards[MAX_RAW_QUERY_COMPONENTS];
		for (uint32_t c = 0; c < n; ++c)
			guards[c].emplace(*sets[c]);

		RawChunk chunk;
		chunk.columnCount = n;
		chunk.columns = columns;
		chunk.strides = strides;
		chunk.contiguous = contiguous;

		if (contiguous)
		{
			const uint32_t step = chunkSize == 0 ? count : chunkSize;
			const Entity* entities = sets[0]->entities().data();
			for (uint32_t begin = 0; begin < count; begin += step)
			{
				const uint32_t end = std::min(begin + step, count);
				for (uint32_t c = 0; c < n; ++c)
					columns[c] = static_cast<std::byte*>(sets[c]->rawData()) + static_cast<size_t>(begin) * strides[c];
				chunk.entities = entities + begin;
				chunk.count = end - begin;
				func(context, chunk);
			}
			return true;
		}

		/*Gather: walk the smallest storage, keep entities that have every type, and pass their slots. Small
		  queries use stack buffers, so typical calls do not allocate.*/
		constexpr uint32_t STACK_CHUNK = 256;
		constexpr uint32_t STACK_COLUMNS = 8;
		const uint32_t step = chunkSize == 0 ? STACK_CHUNK : chunkSize;
		Entity stackEntities[STACK_CHUNK];
		uint32_t stackSlots[STACK_COLUMNS * STACK_CHUNK];
		std::vector<Entity> heapEntities;
		std::vector<uint32_t> heapSlots;
		Entity* gathered = stackEntities;
		uint32_t* slotStorage = stackSlots;
		if (step > STACK_CHUNK || n > STACK_COLUMNS)
		{
			heapEntities.resize(step);
			heapSlots.resize(static_cast<size_t>(step) * n);
			gathered = heapEntities.data();
			slotStorage = heapSlots.data();
		}
		uint32_t* slotColumns[MAX_RAW_QUERY_COMPONENTS];
		for (uint32_t c = 0; c < n; ++c)
		{
			slotColumns[c] = slotStorage + static_cast<size_t>(c) * step;
			columns[c] = sets[c]->rawData();
		}
		chunk.entities = gathered;
		chunk.slots = slotColumns;

		const Entity* entities = driver->entities().data();
		uint32_t filled = 0;
		for (uint32_t i = 0; i < count; ++i)
		{
			const Entity ent = entities[i];
			bool skip = false;
			for (uint32_t x = 0; x < excludedCount && !skip; ++x)
				skip = excluded[x]->contains(ent);
			for (uint32_t c = 0; c < n && !skip; ++c)
			{
				const uint32_t slot = sets[c]->slotOf(ent, i);
				skip = slot == SparseSet::NPOS;
				slotColumns[c][filled] = slot;
			}
			if (skip)
				continue;
			gathered[filled++] = ent;
			if (filled == step)
			{
				chunk.count = filled;
				func(context, chunk);
				filled = 0;
			}
		}
		if (filled > 0)
		{
			chunk.count = filled;
			func(context, chunk);
		}
		return true;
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
