#ifndef MP6_REL_CPP_STATE_H
#define MP6_REL_CPP_STATE_H

/* Included inside one REL namespace after <new> and <cstring>. Storage has
 * no C++ startup constructor: the generated REL lifecycle owns the object. */
template <class T> void mp6_rel_destroy_object(T &object)
{
    object.~T();
}

#define MP6_REL_OBJECT_IMPL(Type, name, ...) \
    alignas(Type) unsigned char mp6_object_storage_##name[sizeof(Type)]; \
    Type &name = *reinterpret_cast<Type *>(mp6_object_storage_##name); \
    static void mp6_object_construct_##name() { \
        std::memset(mp6_object_storage_##name, 0, sizeof(Type)); \
        ::new (static_cast<void *>(mp6_object_storage_##name)) Type __VA_ARGS__; \
    } \
    static void mp6_object_destroy_##name() { mp6_rel_destroy_object(name); }

/* Expand REL symbol aliases before composing the private storage/hook names. */
#define MP6_REL_OBJECT(Type, name) MP6_REL_OBJECT_IMPL(Type, name, )
#define MP6_REL_OBJECT_INIT(Type, name, ...) MP6_REL_OBJECT_IMPL(Type, name, (__VA_ARGS__))
#define MP6_REL_OBJECT_CONSTRUCT_IMPL(name) mp6_object_construct_##name();
#define MP6_REL_OBJECT_CONSTRUCT(name) MP6_REL_OBJECT_CONSTRUCT_IMPL(name)
#define MP6_REL_OBJECT_DESTROY_IMPL(name) mp6_object_destroy_##name();
#define MP6_REL_OBJECT_DESTROY(name) MP6_REL_OBJECT_DESTROY_IMPL(name)

/* Each template specialization's slot has a trivial, constant initializer.
 * It is linked only when a singleton is constructed and unlinked on unload.
 * No game heap allocation or process-wide C++ initializer is involved. */
struct Mp6RelSingletonSlot {
    void *address;
    void (*clear)(void *);
    Mp6RelSingletonSlot *next;
    bool linked;
};

template <class Tag = void> struct Mp6RelSingletonRegistry {
    static Mp6RelSingletonSlot *head;
};
template <class Tag> Mp6RelSingletonSlot *Mp6RelSingletonRegistry<Tag>::head;

template <class T, T **Instance> void mp6_rel_register_singleton()
{
    static Mp6RelSingletonSlot mp6_rel_singleton_slot = {
        Instance, [](void *address) { *static_cast<T **>(address) = nullptr; }, nullptr, false
    };
    if (!mp6_rel_singleton_slot.linked) {
        mp6_rel_singleton_slot.next = Mp6RelSingletonRegistry<>::head;
        mp6_rel_singleton_slot.linked = true;
        Mp6RelSingletonRegistry<>::head = &mp6_rel_singleton_slot;
    }
}

inline void mp6_rel_reset_singletons()
{
    while (Mp6RelSingletonRegistry<>::head) {
        Mp6RelSingletonSlot *slot = Mp6RelSingletonRegistry<>::head;
        Mp6RelSingletonRegistry<>::head = slot->next;
        slot->clear(slot->address);
        slot->next = nullptr;
        slot->linked = false;
    }
}

#endif
