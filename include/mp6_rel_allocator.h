#ifndef MP6_REL_ALLOCATOR_H
#define MP6_REL_ALLOCATOR_H

/* Included inside one REL namespace, after the host standard headers. These
 * operators are class members: the executable's global allocator is untouched. */
void *mp6_rel_allocate(std::size_t byteCount);
void mp6_rel_release(void *allocation) noexcept;
void releaseHeapMemory();

#define MP6_REL_ALLOCATORS \
    static void *operator new(std::size_t bytes) { return mp6_rel_allocate(bytes); } \
    static void *operator new[](std::size_t bytes) { return mp6_rel_allocate(bytes); } \
    static void operator delete(void *ptr) noexcept { mp6_rel_release(ptr); } \
    static void operator delete[](void *ptr) noexcept { mp6_rel_release(ptr); } \
    static void operator delete(void *ptr, std::size_t) noexcept { mp6_rel_release(ptr); } \
    static void operator delete[](void *ptr, std::size_t) noexcept { mp6_rel_release(ptr); } \
    static void *operator new(std::size_t, void *storage) noexcept { return storage; } \
    static void operator delete(void *, void *) noexcept {}

template <class T> struct RelAllocator {
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using is_always_equal = std::true_type;
    template <class U> struct rebind { using other = RelAllocator<U>; };

    RelAllocator() noexcept = default;
    template <class U> RelAllocator(const RelAllocator<U> &) noexcept {}

    T *allocate(std::size_t count)
    {
        static_assert(alignof(T) <= 32, "REL heap alignment exceeded");
        if (count > max_size()) std::abort();
        return static_cast<T *>(mp6_rel_allocate(count * sizeof(T)));
    }
    void deallocate(T *storage, std::size_t) noexcept { mp6_rel_release(storage); }
    std::size_t max_size() const noexcept
    {
        return (std::numeric_limits<std::size_t>::max)() / sizeof(T);
    }
};

template <class T, class U>
bool operator==(const RelAllocator<T> &, const RelAllocator<U> &) noexcept { return true; }
template <class T, class U>
bool operator!=(const RelAllocator<T> &, const RelAllocator<U> &) noexcept { return false; }

template <class T> using RelVector = std::vector<T, RelAllocator<T>>;
template <class T> using RelList = std::list<T, RelAllocator<T>>;
template <class Key, class Value, class Compare = std::less<Key>>
using RelMap = std::map<Key, Value, Compare, RelAllocator<std::pair<const Key, Value>>>;
template <class Key, class Value, class Compare = std::less<Key>>
using RelMultiMap = std::multimap<Key, Value, Compare, RelAllocator<std::pair<const Key, Value>>>;
template <class Key, class Compare = std::less<Key>>
using RelSet = std::set<Key, Compare, RelAllocator<Key>>;
template <class T, class Container = RelVector<T>, class Compare = std::less<T>>
using RelPriorityQueue = std::priority_queue<T, Container, Compare>;

#endif
