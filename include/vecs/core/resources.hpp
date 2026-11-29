#pragma once
#include "config.hpp"
#include "snapshot.hpp"
#include "type_id.hpp"

#include <memory>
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

		detail::TypeMap<std::unique_ptr<Base>> m_resources;
	};
}
