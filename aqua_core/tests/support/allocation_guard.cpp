#include "support/allocation_guard.h"

#include <cstdlib>
#include <new>

#ifdef _WIN32
#include <malloc.h>
#endif

namespace {
thread_local bool g_capture_active = false;
thread_local std::size_t g_allocation_count = 0;

void note_allocation() noexcept
{
    if (g_capture_active) {
        ++g_allocation_count;
    }
}

void* alloc_aligned(std::size_t size, std::size_t alignment) noexcept
{
#ifdef _WIN32
    return ::_aligned_malloc(size == 0 ? 1 : size, alignment);
#else
    void* ptr = nullptr;
    if (::posix_memalign(&ptr, alignment, size == 0 ? 1 : size) != 0) {
        return nullptr;
    }
    return ptr;
#endif
}

void free_aligned(void* ptr) noexcept
{
#ifdef _WIN32
    ::_aligned_free(ptr);
#else
    std::free(ptr);
#endif
}
} // namespace

namespace aqua::test {

void begin_allocation_capture() noexcept
{
    g_allocation_count = 0;
    g_capture_active = true;
}

std::size_t end_allocation_capture() noexcept
{
    g_capture_active = false;
    return g_allocation_count;
}

std::size_t current_allocation_count() noexcept
{
    return g_allocation_count;
}

} // namespace aqua::test

void* operator new(std::size_t size)
{
    note_allocation();
    if (void* p = std::malloc(size == 0 ? 1 : size)) {
        return p;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    note_allocation();
    return std::malloc(size == 0 ? 1 : size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    return ::operator new(size, std::nothrow);
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    note_allocation();
    if (void* p = alloc_aligned(size, static_cast<std::size_t>(alignment))) {
        return p;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
    return ::operator new(size, alignment);
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    note_allocation();
    return alloc_aligned(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return ::operator new(size, alignment, std::nothrow);
}

void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete[](void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, const std::nothrow_t&) noexcept
{
    std::free(ptr);
}

void operator delete[](void* ptr, const std::nothrow_t&) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::align_val_t) noexcept
{
    free_aligned(ptr);
}

void operator delete[](void* ptr, std::align_val_t) noexcept
{
    free_aligned(ptr);
}

void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept
{
    free_aligned(ptr);
}

void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept
{
    free_aligned(ptr);
}
