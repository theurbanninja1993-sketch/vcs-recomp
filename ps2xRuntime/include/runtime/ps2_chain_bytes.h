#ifndef PS2_CHAIN_BYTES_H
#define PS2_CHAIN_BYTES_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

// The bytes of a DMA chain. A plain buffer that never clears what it is about to
// be filled with, and that a writer can fill through a pointer: a chain is tens
// of thousands of pieces of 8 to a few hundred bytes, several MB a frame.
class Ps2ChainBytes
{
public:
    uint8_t *data() { return m_data.get(); }
    const uint8_t *data() const { return m_data.get(); }
    size_t size() const { return m_size; }
    size_t capacity() const { return m_capacity; }
    bool empty() const { return m_size == 0u; }
    void clear() { m_size = 0u; }

    // Room for this many bytes; keeps the contents.
    void reserve(size_t bytes)
    {
        if (bytes <= m_capacity)
            return;
        std::unique_ptr<uint8_t[]> data(new uint8_t[bytes]);
        if (m_size != 0u)
            std::memcpy(data.get(), m_data.get(), m_size);
        m_data = std::move(data);
        m_capacity = bytes;
    }

    // After writing through data(): at most capacity().
    void setSize(size_t bytes) { m_size = bytes; }

    void append(const uint8_t *from, size_t bytes)
    {
        if (m_capacity - m_size < bytes)
            reserve(std::max(m_size + bytes, m_capacity * 2u));
        if (bytes != 0u)
            std::memcpy(m_data.get() + m_size, from, bytes);
        m_size += bytes;
    }

    Ps2ChainBytes() = default;
    Ps2ChainBytes(Ps2ChainBytes &&other) noexcept
        : m_data(std::move(other.m_data)), m_size(other.m_size), m_capacity(other.m_capacity)
    {
        other.m_size = other.m_capacity = 0u;
    }
    Ps2ChainBytes &operator=(Ps2ChainBytes &&other) noexcept
    {
        if (this != &other)
        {
            m_data = std::move(other.m_data);
            m_size = other.m_size;
            m_capacity = other.m_capacity;
            other.m_size = other.m_capacity = 0u;
        }
        return *this;
    }

private:
    std::unique_ptr<uint8_t[]> m_data;
    size_t m_size = 0u, m_capacity = 0u;
};

#endif
