#pragma once
#include "config.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

namespace VECS
{
	/* A binary copy of a Universe's state (entities, components, resources), made by Universe::saveSnapshot and
	   applied by Universe::loadSnapshot. Reuse one Snapshot object to avoid reallocating every frame (rollback).
	   The format is a raw memory image: it is only valid for the same build of the same program
	   (same component types and layouts, same compiler and architecture). */
	class Snapshot
	{
	public:
		std::span<const std::byte> bytes() const { return m_data; }
		size_t size() const { return m_data.size(); }
		bool empty() const { return m_data.empty(); }
		void clear() { m_data.clear(); }
		void reserve(size_t bytes) { m_data.reserve(bytes); }

		/* Replaces the contents with bytes previously obtained from bytes() (e.g. read from a save file). */
		void assign(std::span<const std::byte> data) { m_data.assign(data.begin(), data.end()); }

	private:
		friend class ByteWriter;
		friend class Universe;
		std::vector<std::byte> m_data;
	};

	/* Appends raw bytes to a Snapshot. */
	class ByteWriter
	{
	public:
		explicit ByteWriter(Snapshot& snapshot) : m_data(snapshot.m_data) {}

		void bytes(const void* data, size_t size)
		{
			if (size == 0)
				return;
			const size_t offset = m_data.size();
			m_data.resize(offset + size);
			std::memcpy(m_data.data() + offset, data, size);
		}

		template<typename T>
		void value(const T& v)
		{
			static_assert(std::is_trivially_copyable_v<T>);
			bytes(&v, sizeof(T));
		}

		template<typename T, typename Alloc>
		void array(const std::vector<T, Alloc>& v)
		{
			static_assert(std::is_trivially_copyable_v<T>);
			value(static_cast<uint64_t>(v.size()));
			bytes(v.data(), v.size() * sizeof(T));
		}

	private:
		std::vector<std::byte>& m_data;
	};

	/* Reads raw bytes back; every read is bounds checked and failure is sticky. */
	class ByteReader
	{
	public:
		explicit ByteReader(std::span<const std::byte> data) : m_data(data) {}

		bool bytes(void* out, size_t size)
		{
			if (!m_ok || m_data.size() - m_offset < size)
				return m_ok = false;
			if (size)
				std::memcpy(out, m_data.data() + m_offset, size);
			m_offset += size;
			return true;
		}

		bool skip(size_t size)
		{
			if (!m_ok || m_data.size() - m_offset < size)
				return m_ok = false;
			m_offset += size;
			return true;
		}

		template<typename T>
		bool value(T& v)
		{
			static_assert(std::is_trivially_copyable_v<T>);
			return bytes(&v, sizeof(T));
		}

		/* Reads an element count written by ByteWriter::array and checks the bytes are present. */
		bool arrayCount(uint64_t& count, size_t elementSize)
		{
			if (!value(count))
				return false;
			if (elementSize != 0 && count > (m_data.size() - m_offset) / elementSize)
				return m_ok = false;
			return true;
		}

		/* Reads an array into an existing vector. With allowGrow false it fails instead of reallocating. */
		template<typename T, typename Alloc>
		bool array(std::vector<T, Alloc>& v, bool allowGrow)
		{
			static_assert(std::is_trivially_copyable_v<T>);
			uint64_t count = 0;
			if (!arrayCount(count, sizeof(T)))
				return false;
			if (!allowGrow && count > v.capacity())
				return m_ok = false;
			v.resize(static_cast<size_t>(count));
			return bytes(v.data(), v.size() * sizeof(T));
		}

		bool ok() const { return m_ok; }
		bool atEnd() const { return m_offset == m_data.size(); }

	private:
		std::span<const std::byte> m_data;
		size_t m_offset = 0;
		bool m_ok = true;
	};
}
