/* operator new/delete -> malloc/free hooks, tagged with the kind for mismatch detection */
#include <cstdlib>
#include <new>

#define VX_EXPORT __attribute__((visibility("default")))

/* same values as VX_KIND_* in internal.h */
enum
{
    VX_KIND_MALLOC = 0,
    VX_KIND_NEW = 1,
    VX_KIND_NEW_ARRAY = 2
};

extern "C" void vx_cpp_set_alloc_kind(int kind);
extern "C" void vx_cpp_set_dealloc_kind(int kind);

static inline void *vx_new(std::size_t size, int kind)
{
    if (size == 0)
        size = 1;
    vx_cpp_set_alloc_kind(kind);
    void *ptr = std::malloc(size);
    vx_cpp_set_alloc_kind(VX_KIND_MALLOC);
    return ptr;
}

static inline void vx_delete(void *ptr, int kind)
{
    vx_cpp_set_dealloc_kind(kind);
    std::free(ptr);
}

VX_EXPORT void *operator new(std::size_t size)
{
    void *ptr = vx_new(size, VX_KIND_NEW);
    if (!ptr)
        throw std::bad_alloc();
    return ptr;
}

VX_EXPORT void *operator new[](std::size_t size)
{
    void *ptr = vx_new(size, VX_KIND_NEW_ARRAY);
    if (!ptr)
        throw std::bad_alloc();
    return ptr;
}

VX_EXPORT void operator delete(void *ptr) noexcept
{
    vx_delete(ptr, VX_KIND_NEW);
}

VX_EXPORT void operator delete[](void *ptr) noexcept
{
    vx_delete(ptr, VX_KIND_NEW_ARRAY);
}

VX_EXPORT void operator delete(void *ptr, std::size_t size) noexcept
{
    (void)size;
    vx_delete(ptr, VX_KIND_NEW);
}

VX_EXPORT void operator delete[](void *ptr, std::size_t size) noexcept
{
    (void)size;
    vx_delete(ptr, VX_KIND_NEW_ARRAY);
}

VX_EXPORT void *operator new(std::size_t size, const std::nothrow_t &) noexcept
{
    return vx_new(size, VX_KIND_NEW);
}

VX_EXPORT void *operator new[](std::size_t size, const std::nothrow_t &) noexcept
{
    return vx_new(size, VX_KIND_NEW_ARRAY);
}

VX_EXPORT void operator delete(void *ptr, const std::nothrow_t &) noexcept
{
    vx_delete(ptr, VX_KIND_NEW);
}

VX_EXPORT void operator delete[](void *ptr, const std::nothrow_t &) noexcept
{
    vx_delete(ptr, VX_KIND_NEW_ARRAY);
}

#if __cplusplus >= 201703L
static inline std::size_t align_up(std::size_t size, std::align_val_t al)
{
    std::size_t alignment = static_cast<std::size_t>(al);
    if (alignment == 0)
        return size;
    return ((size + alignment - 1) / alignment) * alignment;
}

static inline void *vx_new_aligned(std::size_t size, std::align_val_t al, int kind)
{
    if (size == 0)
        size = 1;
    vx_cpp_set_alloc_kind(kind);
    void *ptr = std::aligned_alloc(static_cast<std::size_t>(al), align_up(size, al));
    vx_cpp_set_alloc_kind(VX_KIND_MALLOC);
    return ptr;
}

VX_EXPORT void *operator new(std::size_t size, std::align_val_t al)
{
    void *ptr = vx_new_aligned(size, al, VX_KIND_NEW);
    if (!ptr)
        throw std::bad_alloc();
    return ptr;
}

VX_EXPORT void *operator new[](std::size_t size, std::align_val_t al)
{
    void *ptr = vx_new_aligned(size, al, VX_KIND_NEW_ARRAY);
    if (!ptr)
        throw std::bad_alloc();
    return ptr;
}

VX_EXPORT void operator delete(void *ptr, std::align_val_t al) noexcept
{
    (void)al;
    vx_delete(ptr, VX_KIND_NEW);
}

VX_EXPORT void operator delete[](void *ptr, std::align_val_t al) noexcept
{
    (void)al;
    vx_delete(ptr, VX_KIND_NEW_ARRAY);
}

VX_EXPORT void operator delete(void *ptr, std::size_t size, std::align_val_t al) noexcept
{
    (void)size;
    (void)al;
    vx_delete(ptr, VX_KIND_NEW);
}

VX_EXPORT void operator delete[](void *ptr, std::size_t size, std::align_val_t al) noexcept
{
    (void)size;
    (void)al;
    vx_delete(ptr, VX_KIND_NEW_ARRAY);
}

VX_EXPORT void *operator new(std::size_t size, std::align_val_t al, const std::nothrow_t &) noexcept
{
    return vx_new_aligned(size, al, VX_KIND_NEW);
}

VX_EXPORT void *operator new[](std::size_t size, std::align_val_t al, const std::nothrow_t &) noexcept
{
    return vx_new_aligned(size, al, VX_KIND_NEW_ARRAY);
}

VX_EXPORT void operator delete(void *ptr, std::align_val_t al, const std::nothrow_t &) noexcept
{
    (void)al;
    vx_delete(ptr, VX_KIND_NEW);
}

VX_EXPORT void operator delete[](void *ptr, std::align_val_t al, const std::nothrow_t &) noexcept
{
    (void)al;
    vx_delete(ptr, VX_KIND_NEW_ARRAY);
}
#endif
