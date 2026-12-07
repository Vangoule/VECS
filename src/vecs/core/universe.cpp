#include "vecs/utils/stable_sort.hpp"
#include "vecs/core/universe.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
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
			m_destroySortScratch.reserve(capacity.actions);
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
		if (!func)
			return false;
		RawQueryIterator iterator(*this, query, chunkSize);
		if (!iterator.isValid())
			return false;
		RawChunk chunk;
		while (iterator.next(chunk))
			func(context, chunk);
		return true;
	}

	RawQueryIterator::RawQueryIterator(Universe& universe, const RawQuery& query, uint32_t chunkSize)
	{
		const size_t columnCount = query.components.size();
		if (columnCount == 0 || columnCount > MAX_RAW_QUERY_COMPONENTS || query.exclude.size() > MAX_RAW_QUERY_COMPONENTS)
			return;
		m_valid = true;
		const uint32_t n = static_cast<uint32_t>(columnCount);
		m_columnCount = n;
		ComponentManager& components = *universe.getComponentManager();

		for (uint32_t c = 0; c < n; ++c)
		{
			detail::checkAccessRaw(query.components[c], ((query.writeMask >> c) & 1) != 0);
			m_sets[c] = components.findStorage(query.components[c]);
			if (!m_sets[c])
				return; /*nothing of this type exists: zero chunks*/
			m_strides[c] = m_sets[c]->componentSize();
		}
		for (const uint64_t id : query.exclude)
			if (const SparseSet* set = components.findStorage(id))
				m_excluded[m_excludedCount++] = set;

		m_driver = m_sets[0];
		for (uint32_t c = 1; c < n; ++c)
			if (m_sets[c]->size() < m_driver->size())
				m_driver = m_sets[c];

		/*Contiguous when every visited slot lines up: one type, or an owning group of exactly these types.*/
		m_contiguous = m_excludedCount == 0 && n == 1;
		m_count = m_driver->size();
		if (n > 1 && m_excludedCount == 0)
		{
			const Group* group = m_sets[0]->group();
			bool allOwned = group != nullptr;
			for (uint32_t c = 1; c < n && allOwned; ++c)
				allOwned = m_sets[c]->group() == group;
			if (allOwned && group->owned().size() == n)
			{
				m_contiguous = true;
				m_count = group->size();
			}
		}
		if (m_count == 0)
			return;

		for (uint32_t c = 0; c < n; ++c)
			m_guards[c].emplace(*m_sets[c]);

		if (m_contiguous)
		{
			m_step = chunkSize == 0 ? m_count : chunkSize;
			return;
		}

		/*Gather: walk the smallest storage, keep entities that have every type, and pass their slots. Small
		  queries use the iterator's own buffers, so typical queries do not allocate.*/
		m_step = chunkSize == 0 ? INLINE_CHUNK : chunkSize;
		m_gathered = m_inlineEntities;
		uint32_t* slotStorage = m_inlineSlots;
		if (m_step > INLINE_CHUNK || n > INLINE_COLUMNS)
		{
			m_heapEntities.resize(m_step);
			m_heapSlots.resize(static_cast<size_t>(m_step) * n);
			m_gathered = m_heapEntities.data();
			slotStorage = m_heapSlots.data();
		}
		for (uint32_t c = 0; c < n; ++c)
		{
			m_slotColumns[c] = slotStorage + static_cast<size_t>(c) * m_step;
			m_columns[c] = m_sets[c]->rawData();
		}
	}

	RawQueryIterator::~RawQueryIterator() = default;

	bool RawQueryIterator::next(RawChunk& chunk)
	{
		if (m_position >= m_count)
			return false;
		const uint32_t n = m_columnCount;
		chunk.columnCount = n;
		chunk.columns = m_columns;
		chunk.strides = m_strides;
		chunk.contiguous = m_contiguous;

		if (m_contiguous)
		{
			const uint32_t begin = m_position;
			const uint32_t end = std::min(begin + m_step, m_count);
			for (uint32_t c = 0; c < n; ++c)
				m_columns[c] = static_cast<std::byte*>(m_sets[c]->rawData()) + static_cast<size_t>(begin) * m_strides[c];
			chunk.entities = m_sets[0]->entities().data() + begin;
			chunk.count = end - begin;
			chunk.slots = nullptr;
			m_position = end;
			return true;
		}

		/*Storages filled in the same order (entities given their components together) hold the
		  same entities at the same slots: when every one matches the driver over the next batch
		  (one memcmp each), the batch is handed over as plain arrays, with nothing gathered.*/
		if (m_excludedCount == 0)
		{
			const uint32_t begin = m_position;
			const uint32_t end = std::min(begin + m_step, m_count);
			const Entity* driverEntities = m_driver->entities().data() + begin;
			bool inStep = true;
			for (uint32_t c = 0; c < n && inStep; ++c)
				inStep = m_sets[c] == m_driver
					|| (m_sets[c]->size() >= end && std::memcmp(m_sets[c]->entities().data() + begin, driverEntities, sizeof(Entity) * (end - begin)) == 0);
			if (inStep)
			{
				for (uint32_t c = 0; c < n; ++c)
					m_runColumns[c] = static_cast<std::byte*>(m_columns[c]) + static_cast<size_t>(begin) * m_strides[c];
				chunk.columns = m_runColumns;
				chunk.contiguous = true;
				chunk.entities = driverEntities;
				chunk.count = end - begin;
				chunk.slots = nullptr;
				m_position = end;
				return true;
			}
		}

		/*Locals, not members, in the loop: the slot stores are uint32_t writes the compiler would
		  otherwise have to assume change m_position and m_count.*/
		const Entity* entities = m_driver->entities().data();
		const uint32_t count = m_count;
		const uint32_t step = m_step;
		const uint32_t excludedCount = m_excludedCount;
		Entity* gathered = m_gathered;
		uint32_t position = m_position;
		uint32_t filled = 0;
		while (position < count && filled < step)
		{
			const uint32_t i = position++;
			const Entity ent = entities[i];
			bool skip = false;
			for (uint32_t x = 0; x < excludedCount && !skip; ++x)
				skip = m_excluded[x]->contains(ent);
			for (uint32_t c = 0; c < n && !skip; ++c)
			{
				const uint32_t slot = m_sets[c]->slotOf(ent, i);
				skip = slot == SparseSet::NPOS;
				m_slotColumns[c][filled] = slot;
			}
			if (skip)
				continue;
			gathered[filled++] = ent;
		}
		m_position = position;
		if (filled == 0)
			return false;
		chunk.entities = m_gathered;
		chunk.count = filled;
		chunk.slots = m_slotColumns;
		return true;
	}

	size_t Universe::memoryUsage() const
	{
		return m_entityManager.memoryUsage() + m_componentManager.memoryUsage() + m_actionQueue.memoryUsage()
			+ m_destroyQueue.capacity() * sizeof(std::pair<RequestKey, Entity>);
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
			detail::stableSort(m_destroyQueue, m_destroySortScratch, [](const auto& a, const auto& b) { return a.first < b.first; });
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
				ent = m_destroyQueue[processed].second;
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
		m_destroyQueue.emplace_back(detail::nextRequestKey(), ent);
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

	namespace
	{
		/*Word-at-a-time hashing; not cryptographic, only for comparing states.*/
		class StateHasher
		{
		public:
			void word(uint64_t value)
			{
				m_hash ^= value + 0x9e3779b97f4a7c15ull + (m_hash << 6) + (m_hash >> 2);
				m_hash *= 0xff51afd7ed558ccdull;
				m_hash ^= m_hash >> 32;
			}

			void bytes(const void* data, size_t size)
			{
				const auto* p = static_cast<const unsigned char*>(data);
				word(size);
				for (; size >= 8; size -= 8, p += 8)
				{
					uint64_t value;
					std::memcpy(&value, p, 8);
					word(value);
				}
				if (size > 0)
				{
					uint64_t value = 0;
					std::memcpy(&value, p, size);
					word(value);
				}
			}

			uint64_t result() const { return m_hash; }

		private:
			uint64_t m_hash = 0xcbf29ce484222325ull;
		};
	}

	uint64_t Universe::hashState() const
	{
		VECS_ASSERT(pendingCount() == 0, "Universe::hashState with pending deferred requests; call tick() first");
		StateHasher hasher;

		const auto generations = m_entityManager.generations();
		hasher.word(generations.size());
		hasher.bytes(generations.data(), generations.size_bytes());
		const auto freeIndices = m_entityManager.freeIndices();
		hasher.bytes(freeIndices.data(), freeIndices.size_bytes());

		std::vector<SparseSet*> storages(m_componentManager.storages().begin(), m_componentManager.storages().end());
		std::sort(storages.begin(), storages.end(), [](const SparseSet* a, const SparseSet* b) { return a->typeId() < b->typeId(); });
		for (SparseSet* storage : storages)
		{
			hasher.word(storage->typeId());
			hasher.word(storage->size());
			const uint32_t size = storage->emptyType() ? 0 : storage->componentSize();
			for (uint32_t index = 0; index < generations.size(); ++index)
			{
				const Entity ent{ index, generations[index] };
				if (!storage->contains(ent))
					continue;
				hasher.word(index);
				if (size > 0)
					hasher.bytes(storage->getRaw(ent), size);
			}
		}

		struct Resource
		{
			uint64_t key;
			const void* data;
			size_t size;
		};
		std::vector<Resource> resources;
		m_resources.forEachTrivial([&](uint64_t key, const void* data, size_t size) { resources.push_back({ key, data, size }); });
		std::sort(resources.begin(), resources.end(), [](const Resource& a, const Resource& b) { return a.key < b.key; });
		for (const Resource& resource : resources)
		{
			hasher.word(resource.key);
			hasher.bytes(resource.data, resource.size);
		}
		return hasher.result();
	}
}
