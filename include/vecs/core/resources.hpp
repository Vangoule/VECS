#pragma once
#include "config.hpp"
#include "snapshot.hpp"
#include "type_id.hpp"

#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace VECS
{
	/* One instance per type of global data (time, input, settings, random seed...), owned by a Universe.
	   Any object type can be a resource. Trivially copyable resources are included in snapshots. */
	class ResourceStore
	{
	public:
		/* Creates or replaces the resource and returns it. */
		template<typename T, typename... Args>
		T& set(Args&&... args)
		{
			auto& slot = m_resources[typeHash<T>];
			auto holder = std::make_unique<Holder<T>>(std::forward<Args>(args)...);
			T& ref = holder->value;
			slot = std::move(holder);
			return ref;
		}

		template<typename T>
		T* get()
		{
			auto* slot = m_resources.find(typeHash<T>);
			return (slot && *slot) ? &static_cast<Holder<T>&>(**slot).value : nullptr;
		}

		template<typename T>
		const T* get() const { return const_cast<ResourceStore*>(this)->get<T>(); }

		template<typename T>
		bool has() const { return get<T>() != nullptr; }

		template<typename T>
		bool remove()
		{
			auto* slot = m_resources.find(typeHash<T>);
			if (!slot || !*slot)
				return false;
			slot->reset();
			return true;
		}

		/* A resource's bytes by its key, of either kind (typed or raw); nullptr when there is none. */
		void* getRaw(uint64_t key)
		{
			auto* slot = m_resources.find(key);
			return (slot && *slot) ? (*slot)->data() : nullptr;
		}

		const void* getRaw(uint64_t key) const { return const_cast<ResourceStore*>(this)->getRaw(key); }

		/* Creates or replaces a resource known only by its layout (a type described at run time):
		   `size` bytes aligned to `alignment`, copied from `initial` (zeros when null). It is plain
		   data, so snapshots hold it. Never read it with get<T>: use getRaw. */
		void* setRaw(uint64_t key, size_t size, size_t alignment, const void* initial, std::string_view name)
		{
			auto holder = std::make_unique<RawHolder>(size, alignment, initial, name);
			void* data = holder->data();
			m_resources[key] = std::move(holder);
			return data;
		}

		bool removeRaw(uint64_t key)
		{
			auto* slot = m_resources.find(key);
			if (!slot || !*slot)
				return false;
			slot->reset();
			return true;
		}

		/* The size of the resource under `key`, or 0 when there is none. */
		size_t sizeOf(uint64_t key) const
		{
			const auto* slot = m_resources.find(key);
			return (slot && *slot) ? (*slot)->size() : 0;
		}

		/* Snapshot support: writes every trivially copyable resource. */
		void write(ByteWriter& writer) const
		{
			uint32_t count = 0;
			m_resources.forEach([&](uint64_t, const std::unique_ptr<Base>& r) { count += (r && r->triviallyCopyable()) ? 1 : 0; });
			writer.value(count);
			m_resources.forEach([&](uint64_t key, const std::unique_ptr<Base>& r) {
				if (!r || !r->triviallyCopyable())
					return;
				writer.value(key);
				writer.value(static_cast<uint64_t>(r->size()));
				writer.bytes(r->data(), r->size());
			});
		}

		/* Calls f(typeKey, data, size) for every trivially copyable resource (the ones snapshots hold). */
		template<typename Function>
		void forEachTrivial(Function&& f) const
		{
			m_resources.forEach([&](uint64_t key, const std::unique_ptr<Base>& r) {
				if (r && r->triviallyCopyable())
					f(key, static_cast<const Base&>(*r).data(), r->size());
			});
		}

		/* Checks a resource block without modifying anything (apply == false), or applies it. */
		bool read(ByteReader& reader, bool apply)
		{
			uint32_t count = 0;
			if (!reader.value(count))
				return false;
			for (uint32_t i = 0; i < count; ++i)
			{
				uint64_t key = 0, size = 0;
				if (!reader.value(key) || !reader.value(size))
					return false;
				auto* slot = m_resources.find(key);
				if (!slot || !*slot || (*slot)->size() != size || !(*slot)->triviallyCopyable())
					return false; /*the resource must already exist with the same type*/
				if (apply ? !reader.bytes((*slot)->data(), size) : !reader.skip(size))
					return false;
			}
			return true;
		}

		size_t count() const
		{
			size_t n = 0;
			m_resources.forEach([&](uint64_t, const std::unique_ptr<Base>& r) { n += r ? 1 : 0; });
			return n;
		}

		template<typename Function>
		void forEach(Function&& func) const
		{
			m_resources.forEach([&](uint64_t, const std::unique_ptr<Base>& r) { if (r) func(r->name(), r->size()); });
		}

	private:
		struct Base
		{
			virtual ~Base() = default;
			virtual bool triviallyCopyable() const = 0;
			virtual void* data() = 0;
			virtual const void* data() const = 0;
			virtual size_t size() const = 0;
			virtual std::string_view name() const = 0;
		};

		template<typename T>
		struct Holder final : Base
		{
			template<typename... Args>
			explicit Holder(Args&&... args) : value(std::forward<Args>(args)...) {}
			bool triviallyCopyable() const override { return std::is_trivially_copyable_v<T>; }
			void* data() override { return &value; }
			const void* data() const override { return &value; }
			size_t size() const override { return sizeof(T); }
			std::string_view name() const override { return typeName<T>(); }
			T value;
		};

		struct RawHolder final : Base
		{
			RawHolder(size_t bytes, size_t alignment, const void* initial, std::string_view typeName)
				: m_size(bytes), m_alignment(alignment < alignof(std::max_align_t) ? alignof(std::max_align_t) : alignment), m_name(typeName)
			{
				m_data = ::operator new(m_size ? m_size : 1, std::align_val_t(m_alignment));
				if (initial)
					std::memcpy(m_data, initial, m_size);
				else
					std::memset(m_data, 0, m_size);
			}
			~RawHolder() override { ::operator delete(m_data, std::align_val_t(m_alignment)); }
			RawHolder(const RawHolder&) = delete;
			RawHolder& operator=(const RawHolder&) = delete;
			bool triviallyCopyable() const override { return true; }
			void* data() override { return m_data; }
			const void* data() const override { return m_data; }
			size_t size() const override { return m_size; }
			std::string_view name() const override { return m_name; }

			void* m_data = nullptr;
			size_t m_size = 0;
			size_t m_alignment = 0;
			std::string m_name;
		};

		detail::TypeMap<std::unique_ptr<Base>> m_resources;
	};
}
