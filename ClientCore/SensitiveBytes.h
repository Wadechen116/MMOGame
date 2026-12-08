#pragma once
#include <cstddef>

namespace mmo::client {
// Erases the bytes owned by this layer; TLS/OS buffers have separate lifetimes.
inline void EraseBytes(void* data,std::size_t size) noexcept
{
    auto* bytes = static_cast<volatile unsigned char*>(data);
    if (bytes) while (size--) *bytes++ = 0;
}
struct EraseOnExit {
    void* data;
    std::size_t size;
    ~EraseOnExit() { EraseBytes(data,size); }
    EraseOnExit(const EraseOnExit&) = delete;
    EraseOnExit& operator=(const EraseOnExit&) = delete;
    EraseOnExit(void* value,std::size_t count) : data(value),size(count) {}
};
} // namespace mmo::client
