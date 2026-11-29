// Storage for run-time component types: the same sparse set as ComponentStorage<T>, with components kept as
// raw bytes (memcpy only) in a 64-byte aligned array. Lives in the library so its vtable exists once.
#include "vecs/utils/stable_sort.hpp"
#include "vecs/component/component_manager.hpp"
#include "vecs/entity/entity_manager.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <new>

namespace VECS
{
	namespace
	{
		/*Base-from-member: the type description (and its name) must exist before SparseSet keeps a view of it.*/
		struct RuntimeTypeHolder
		{
			explicit RuntimeTypeHolder(const RuntimeComponentDesc& desc)
			{
				m_type.id = desc.id;
				m_type.name = std::string(desc.name);
				m_type.size = desc.size;
				m_type.alignment = desc.alignment;
				if (desc.defaultValue)
				{
					const auto* bytes = static_cast<const std::byte*>(desc.defaultValue);
					m_type.defaultValue.assign(bytes, bytes + desc.size);
				}
			}
			RuntimeComponentType m_type;
		};

		class RuntimeComponentStorage final : private RuntimeTypeHolder, public SparseSet
		{
		public:
			explicit RuntimeComponentStorage(const RuntimeComponentDesc& desc)
				: RuntimeTypeHolder(desc), SparseSet(m_type.id, m_type.name),
				  m_stride(desc.size), m_allocAlignment(std::max<size_t>(desc.alignment, VECS_COMPONENT_ALIGNMENT))
			{
				m_scratch.resize(m_stride);
			}

			~RuntimeComponentStorage() override { release(m_data); }

			/* ---- type-erased access ---- */

			const RuntimeComponentType* runtimeType() const override { return &m_type; }
			uint32_t componentSize() const override { return m_stride; }
			uint32_t componentAlignment() const override { return m_type.alignment; }

			void* getRaw(Entity ent) override
			{
				const uint32_t slot = slotOf(ent);
				return slot != NPOS ? at(slot) : nullptr;
			}

			void* rawData() override { return m_data; }

			void* emplaceRaw(ComponentManager& manager, Entity ent, const void* source) override
			{
				VECS_ASSERT(!ent.isNull(), "Cannot attach a component to a null entity");
				assertNotIterating();
				if (sparseAt(ent.index) != NPOS)
					return nullptr;

				const uint32_t slot = size();
				if (slot >= m_capacity)
					grow(static_cast<size_t>(slot) + 1);
				m_entities.push_back(ent); /*may throw: nothing is committed before it*/
				std::byte* dst = at(slot);
				if (source)
					std::memcpy(dst, source, m_stride);
				else if (!m_type.defaultValue.empty())
					std::memcpy(dst, m_type.defaultValue.data(), m_stride);
				else
					std::memset(dst, 0, m_stride);
				sparseRef(ent.index) = slot;
				notifyAdded(ent);

				EventManager& events = manager.events();
				if (events.hasListeners<Events::RuntimeComponentAttached>())
				{
					Events::RuntimeComponentAttached e;
					e.entity = ent;
					e.typeId = typeId();
					events.emitEvent(e);
				}
				return getRaw(ent); /*a listener may have moved or removed it*/
			}

			bool canEmplaceWithoutAllocating(Entity ent) const override
			{
				return m_entities.size() < m_capacity && m_entities.size() < m_entities.capacity() && hasPageFor(ent.index);
			}

			void reserveComponents(size_t count) override
			{
				if (count > m_capacity)
					reallocate(count);
				m_entities.reserve(count);
			}

			/* ---- removal ---- */

			bool remove(Entity ent) override
			{
				if (slotOf(ent) == NPOS)
					return false;
				assertNotIterating();
				notifyRemoving(ent); /*may move the entity to the end of the group range*/

				const uint32_t slot = slotOf(ent);
				const uint32_t last = size() - 1;
				if (slot != last)
				{
					std::memcpy(at(slot), at(last), m_stride);
					m_entities[slot] = m_entities[last];
					sparseRef(m_entities[slot].index) = slot;
				}
				m_entities.pop_back();
				sparseRef(ent.index) = NPOS;
				return true;
			}

			bool removeAndNotify(Entity ent, EventManager& events) override
			{
				if (!contains(ent))
					return false;
				if (events.hasListeners<Events::RuntimeComponentDetached>())
				{
					Events::RuntimeComponentDetached e;
					e.entity = ent;
					e.typeId = typeId();
					events.emitEvent(e);
				}
				return remove(ent); /*a listener may already have removed it*/
			}

			void clear() override
			{
				assertNotIterating();
				for (const Entity ent : m_entities)
					sparseRef(ent.index) = NPOS;
				m_entities.clear();
				if (m_group)
					m_group->reset();
			}

			void shrinkToFit() override
			{
				if (m_capacity > m_entities.size())
					reallocate(m_entities.size());
				m_entities.shrink_to_fit();
				m_pending.shrink_to_fit();
				m_pendingBytes.shrink_to_fit();
			}

			size_t capacity() const override { return m_capacity; }

			size_t memoryUsage() const override
			{
				return sparseMemoryUsage() + m_capacity * m_stride + m_pending.capacity() * sizeof(PendingOp)
					+ m_pendingBytes.capacity() + m_scratch.capacity() + m_type.defaultValue.capacity();
			}

			/* ---- deferred requests ---- */

			bool queueAttachRaw(Entity ent, const void* source, bool fixed) override
			{
				std::lock_guard lock(m_pendingLock);
				const size_t offset = m_pendingBytes.size();
				if (fixed && (m_pending.size() >= m_pending.capacity() || offset + m_stride > m_pendingBytes.capacity()))
					return false;
				m_pendingBytes.resize(offset + m_stride);
				std::byte* dst = m_pendingBytes.data() + offset;
				if (source)
					std::memcpy(dst, source, m_stride);
				else if (!m_type.defaultValue.empty())
					std::memcpy(dst, m_type.defaultValue.data(), m_stride);
				else
					std::memset(dst, 0, m_stride);
				m_pending.push_back(PendingOp{ ent, offset, true, detail::nextRequestKey() });
				return true;
			}

			bool queueDetachRaw(Entity ent, bool fixed) override
			{
				std::lock_guard lock(m_pendingLock);
				if (fixed && m_pending.size() >= m_pending.capacity())
					return false;
				m_pending.push_back(PendingOp{ ent, 0, false, detail::nextRequestKey() });
				return true;
			}

			size_t pendingCount() const override
			{
				std::lock_guard lock(m_pendingLock);
				return m_pending.size();
			}

			void reservePending(size_t count) override
			{
				std::lock_guard lock(m_pendingLock);
				m_pending.reserve(count);
				m_sortScratch.reserve(count);
				m_pendingBytes.reserve(count * m_stride);
			}

			void clearPending() override
			{
				std::lock_guard lock(m_pendingLock);
				m_pending.clear();
				m_pendingBytes.clear();
				m_applyCount = 0;
			}

			/*Raw requests always go to the locked buffer, so there are no shards to merge.*/
			void flushShards() override {}

			void beginApply() override
			{
				std::lock_guard lock(m_pendingLock);
				detail::stableSort(m_pending, m_sortScratch, [](const PendingOp& a, const PendingOp& b) { return a.key < b.key; });
				m_applyCount = m_pending.size();
			}

			void applyPending(ComponentManager& manager, const EntityManager& entities, const StoragePolicy& policy) override
			{
				const size_t count = m_applyCount;
				if (count == 0)
					return;
				m_applyCount = 0;

				size_t processed = 0;
				struct Cleanup
				{
					RuntimeComponentStorage& storage;
					size_t& processed;
					~Cleanup()
					{
						std::lock_guard lock(storage.m_pendingLock);
						storage.m_pending.erase(storage.m_pending.begin(), storage.m_pending.begin() + static_cast<std::ptrdiff_t>(processed));
						/*Requests queued by listeners while applying keep their byte offsets until everything is applied.*/
						if (storage.m_pending.empty())
							storage.m_pendingBytes.clear();
					}
				} cleanup{ *this, processed };

				while (processed < count)
				{
					PendingOp op;
					{
						std::lock_guard lock(m_pendingLock);
						op = m_pending[processed];
						if (op.attach)
							std::memcpy(m_scratch.data(), m_pendingBytes.data() + op.offset, m_stride);
					}
					++processed;
					if (!entities.isAlive(op.entity))
						continue; /*destroyed before the request was applied*/

					if (op.attach)
					{
						if (contains(op.entity))
							continue;
						if (policy.fixed && !canEmplaceWithoutAllocating(op.entity))
						{
							policy.reportOverflow("VECS: component storage is at its reserved capacity (GrowthPolicy::Fixed)");
							continue;
						}
						emplaceRaw(manager, op.entity, m_scratch.data());
					}
					else
					{
						removeAndNotify(op.entity, manager.events());
					}
				}
			}

			/* ---- snapshots ---- */

			bool triviallyCopyable() const override { return true; }

			void writeSnapshot(ByteWriter& writer) const override
			{
				writer.array(m_entities);
				writer.bytes(m_data, m_entities.size() * m_stride);
				writer.value(m_group ? m_group->signature() : uint64_t(0));
				writer.value(m_group ? m_group->size() : uint32_t(0));
			}

			bool readSnapshot(ByteReader& reader, bool apply, bool allowGrow) override
			{
				uint64_t count = 0;
				if (!reader.arrayCount(count, sizeof(Entity)))
					return false;
				if (!allowGrow && (count > m_entities.capacity() || count > m_capacity))
					return false;
				const size_t n = static_cast<size_t>(count);

				if (!apply)
				{
					uint64_t signature = 0;
					uint32_t groupSize = 0;
					return reader.skip(n * sizeof(Entity)) && reader.skip(n * m_stride)
						&& reader.value(signature) && reader.value(groupSize)
						&& signature == (m_group ? m_group->signature() : uint64_t(0)) && groupSize <= count;
				}

				for (const Entity ent : m_entities)
					sparseRef(ent.index) = NPOS;
				if (n > m_capacity)
					reallocate(n);
				m_entities.resize(n);
				if (!reader.bytes(m_entities.data(), n * sizeof(Entity)) || !reader.bytes(m_data, n * m_stride))
					return false;
				for (uint32_t slot = 0; slot < n; ++slot)
					sparseRef(m_entities[slot].index) = slot;
				uint64_t signature = 0;
				uint32_t groupSize = 0;
				if (!reader.value(signature) || !reader.value(groupSize))
					return false;
				if (m_group)
					m_group->setSize(groupSize);
				return true;
			}

		protected:
			void swapSlots(uint32_t a, uint32_t b) override
			{
				std::swap_ranges(at(a), at(a) + m_stride, at(b));
				std::swap(m_entities[a], m_entities[b]);
				sparseRef(m_entities[a].index) = a;
				sparseRef(m_entities[b].index) = b;
			}

		private:
			struct PendingOp
			{
				Entity entity;
				size_t offset = 0; /*into m_pendingBytes, attaches only*/
				bool attach = false;
				RequestKey key;
			};

			std::byte* at(uint32_t slot) const { return m_data + static_cast<size_t>(slot) * m_stride; }

			void grow(size_t needed) { reallocate(std::max<size_t>({ needed, m_capacity * 2, 16 })); }

			void reallocate(size_t capacity)
			{
				std::byte* data = capacity > 0
					? static_cast<std::byte*>(::operator new(capacity * m_stride, std::align_val_t(m_allocAlignment)))
					: nullptr;
				if (m_data && !m_entities.empty())
					std::memcpy(data, m_data, m_entities.size() * m_stride);
				release(m_data);
				m_data = data;
				m_capacity = capacity;
			}

			void release(std::byte* data) const
			{
				if (data)
					::operator delete(data, std::align_val_t(m_allocAlignment));
			}

			std::byte* m_data = nullptr;
			size_t m_capacity = 0;
			uint32_t m_stride;
			size_t m_allocAlignment;

			std::vector<PendingOp> m_pending;
			std::vector<PendingOp> m_sortScratch;
			std::vector<std::byte> m_pendingBytes;
			std::vector<std::byte> m_scratch; /*one component, used while applying requests*/
			size_t m_applyCount = 0;
			mutable SpinLock m_pendingLock;
		};
	}

	namespace detail
	{
		std::unique_ptr<SparseSet> createRuntimeStorage(const RuntimeComponentDesc& desc)
		{
			if (desc.name.empty() || desc.size == 0 || desc.alignment == 0 || !std::has_single_bit(desc.alignment)
				|| desc.size % desc.alignment != 0)
				return nullptr;
			return std::make_unique<RuntimeComponentStorage>(desc);
		}
	}
}
