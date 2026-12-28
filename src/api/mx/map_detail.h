// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-2] What one network adds to a map of the Networks page, typed (mx/network_map.h, mx/maps/<network>_map.h).
//
// A MapDetail holds one plain struct of a network (kadmap::Node, ratsmap::Step, ...), or nothing. It is read back only
// under its own type: get<kadmap::Node>() gives null for an empty one and for one of another type, never a struct of
// zeros. It is shared and never changed while shared, so a copy costs one reference count, also from another thread
// (BitTorrent's worker posts its maps).
//
// The struct of a network is an aggregate that lists every member once in MX_MAP_FIELDS. That gives it == and !=,
// and the build fails when a member is not in the list: a member added later cannot be left out of the comparison
// the hub uses to skip maps that did not change. The check runs where a MapDetail is made from the struct (Held<T>),
// so a struct that is only stored, never compared by hand, is checked too.
//
// What a part may hold, and what happens otherwise:
//   - members of value types that compare with ==: numbers, enum class (with a zero that means "none" or "not
//     known"), bool, QString, QByteArray, QList<...>, std::array<...>, plain structs with MX_MAP_FIELDS
//   - no C array: it counts once per element, the count differs from the list and the build stops (use std::array)
//   - no bit-field: MX_MAP_FIELDS binds every member to a reference, which a bit-field refuses: the build stops
//   - no reference and no const member: the struct is then not copy-assignable: static_assert below
//   - no constructor, no private or protected member, no virtual function: not an aggregate: static_assert below
//   - no base class: a base counts as one member, so the build stops (unless the base has exactly one member and
//     the list names it, which still compares everything)
//   - no pointer: it would compare addresses (the build cannot see this one; keep parts free of pointers)
//   - no other type (QVariant, QHash, QDateTime, ...): the limits below do not know it, and the build stops; a class
//     of a network's header that is no part brings its own limits (mapOverLimits, mapCutToLimits: MapReason)
//
// The limits (mx/map_limits.h) hold inside a part too: clampToLimits puts every text of a part that does not follow the
// rule of mapText() (too long, or a character it does not keep) through mapText, cuts every byte array to kMapMaxBytes
// and every list to kMapMaxList entries, member by member through MX_MAP_FIELDS. The network's own writer bounds its
// texts and lists by what they mean and counts what it leaves out (ed3kmap::kMaxFiles); this cut only makes sure that
// no part holds a text against the rule or grows without end when a writer forgets, so it counts nothing (MapHub logs
// that a map was cut).
//
// partOf<T>(detail) reads a part where a view wants its values without a test: the part, or a T of defaults.
//
// The type of a part is told apart by the address of a static of keyOf<T>(), one per type only while every library of
// the program is a static one: src/api/CMakeLists.txt stops the configuration when a library of the tree is a shared
// one, and tst_network_map's row oneKeyInEveryLibrary reads parts made in another library.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QString>
#include <QtCore/QtGlobal>

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>

#include "mx/map_limits.h"

namespace mx {

namespace mapfields {
// the brace lists below leave members out on purpose: -Wextra must not warn about them
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wmissing-braces"
#endif
// stands for any member in a brace list that is never evaluated
struct Any {
    template<class T>
    operator T() const;
};
template<class T, class... A>
decltype(void(T{std::declval<A>()...}), std::true_type()) braces(int);
template<class T, class... A>
std::false_type braces(...);
template<class T, class... A>
constexpr std::size_t count()
{
    if constexpr (decltype(braces<T, A..., Any>(0))::value)
        return count<T, A..., Any>();
    else
        return sizeof...(A);
}
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
template<class T, class = void>
struct Listed : std::false_type {};
template<class T>
struct Listed<T, std::void_t<decltype(std::declval<const T &>().fields())>> : std::true_type {};
// the references of MX_MAP_FIELDS, made read only
template<class... A>
std::tuple<const A &...> readOnly(const std::tuple<A &...> &refs)
{
    return refs;
}
// two member pointers name two members (pointers of two types always do)
template<class A, class B>
constexpr bool differ(A a, B b)
{
    if constexpr (std::is_same_v<A, B>)
        return a != b;
    else
        return true;
}
template<std::size_t I, class Tuple, std::size_t... J>
constexpr bool differsFromTheRest(const Tuple &t, std::index_sequence<J...>)
{
    return ((J <= I || differ(std::get<I>(t), std::get<J>(t))) && ...);
}
template<class Tuple, std::size_t... I>
constexpr bool allDiffer(const Tuple &t, std::index_sequence<I...> all)
{
    return (differsFromTheRest<I>(t, all) && ...);
}
template<class T>
constexpr bool eachNamedOnce()
{
    constexpr auto p = T::mapFieldPointers();
    return allDiffer(p, std::make_index_sequence<std::tuple_size_v<decltype(p)>>());
}
} // namespace mapfields

// the members of an aggregate (a C array would count once per element: use std::array)
template<class T>
constexpr std::size_t mapFieldCount()
{
    static_assert(std::is_aggregate_v<T>, "a part of a map is a plain struct");
    return mapfields::count<T>();
}

// every member of T is in its MX_MAP_FIELDS but `unlisted` ones left out on purpose (NetworkMap::taken)
template<class T, std::size_t unlisted = 0>
constexpr bool everyFieldListed()
{
    static_assert(std::is_copy_constructible_v<T> && std::is_copy_assignable_v<T> && std::is_default_constructible_v<T>,
                  "a part of a map has no reference and no const member");
    static_assert(mapfields::eachNamedOnce<T>(), "a member of this struct is named twice in its MX_MAP_FIELDS");
    static_assert(std::tuple_size_v<decltype(std::declval<const T &>().fields())> + unlisted == mapFieldCount<T>(),
                  "a member of this struct is missing from its MX_MAP_FIELDS");
    return true;
}

// a == b, member by member, through T::fields()
template<class T, std::size_t unlisted = 0>
bool sameFields(const T &a, const T &b)
{
    static_assert(everyFieldListed<T, unlisted>());
    return a.fields() == b.fields();
}

// the helpers of MX_MAP_FIELDS: the member pointers of the members it names
#define MX_MAP_PTR_1(T, a) &T::a
#define MX_MAP_PTR_2(T, a, ...) &T::a, MX_MAP_PTR_1(T, __VA_ARGS__)
#define MX_MAP_PTR_3(T, a, ...) &T::a, MX_MAP_PTR_2(T, __VA_ARGS__)
#define MX_MAP_PTR_4(T, a, ...) &T::a, MX_MAP_PTR_3(T, __VA_ARGS__)
#define MX_MAP_PTR_5(T, a, ...) &T::a, MX_MAP_PTR_4(T, __VA_ARGS__)
#define MX_MAP_PTR_6(T, a, ...) &T::a, MX_MAP_PTR_5(T, __VA_ARGS__)
#define MX_MAP_PTR_7(T, a, ...) &T::a, MX_MAP_PTR_6(T, __VA_ARGS__)
#define MX_MAP_PTR_8(T, a, ...) &T::a, MX_MAP_PTR_7(T, __VA_ARGS__)
#define MX_MAP_PTR_9(T, a, ...) &T::a, MX_MAP_PTR_8(T, __VA_ARGS__)
#define MX_MAP_PTR_10(T, a, ...) &T::a, MX_MAP_PTR_9(T, __VA_ARGS__)
#define MX_MAP_PTR_11(T, a, ...) &T::a, MX_MAP_PTR_10(T, __VA_ARGS__)
#define MX_MAP_PTR_12(T, a, ...) &T::a, MX_MAP_PTR_11(T, __VA_ARGS__)
#define MX_MAP_PTR_13(T, a, ...) &T::a, MX_MAP_PTR_12(T, __VA_ARGS__)
#define MX_MAP_PTR_14(T, a, ...) &T::a, MX_MAP_PTR_13(T, __VA_ARGS__)
#define MX_MAP_PTR_15(T, a, ...) &T::a, MX_MAP_PTR_14(T, __VA_ARGS__)
#define MX_MAP_PTR_16(T, a, ...) &T::a, MX_MAP_PTR_15(T, __VA_ARGS__)
#define MX_MAP_PTR_17(T, a, ...) &T::a, MX_MAP_PTR_16(T, __VA_ARGS__)
#define MX_MAP_PTR_18(T, a, ...) &T::a, MX_MAP_PTR_17(T, __VA_ARGS__)
#define MX_MAP_PTR_19(T, a, ...) &T::a, MX_MAP_PTR_18(T, __VA_ARGS__)
#define MX_MAP_PTR_20(T, a, ...) &T::a, MX_MAP_PTR_19(T, __VA_ARGS__)
#define MX_MAP_PTR_21(T, a, ...) &T::a, MX_MAP_PTR_20(T, __VA_ARGS__)
#define MX_MAP_PTR_22(T, a, ...) &T::a, MX_MAP_PTR_21(T, __VA_ARGS__)
#define MX_MAP_PTR_23(T, a, ...) &T::a, MX_MAP_PTR_22(T, __VA_ARGS__)
#define MX_MAP_PTR_24(T, a, ...) &T::a, MX_MAP_PTR_23(T, __VA_ARGS__)
#define MX_MAP_PTR_25(T, a, ...) &T::a, MX_MAP_PTR_24(T, __VA_ARGS__)
#define MX_MAP_PTR_26(T, a, ...) &T::a, MX_MAP_PTR_25(T, __VA_ARGS__)
#define MX_MAP_PTR_27(T, a, ...) &T::a, MX_MAP_PTR_26(T, __VA_ARGS__)
#define MX_MAP_PTR_28(T, a, ...) &T::a, MX_MAP_PTR_27(T, __VA_ARGS__)
#define MX_MAP_PTR_29(T, a, ...) &T::a, MX_MAP_PTR_28(T, __VA_ARGS__)
#define MX_MAP_PTR_30(T, a, ...) &T::a, MX_MAP_PTR_29(T, __VA_ARGS__)
#define MX_MAP_PTR_31(T, a, ...) &T::a, MX_MAP_PTR_30(T, __VA_ARGS__)
#define MX_MAP_PTR_32(T, a, ...) &T::a, MX_MAP_PTR_31(T, __VA_ARGS__)
#define MX_MAP_COUNT_(Type, _1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, _13, _14, _15, _16, _17, _18, _19, _20, _21, _22, _23, _24, _25, _26, _27, _28, _29, _30, _31, _32, N, ...) N
#define MX_MAP_COUNT(...) MX_MAP_COUNT_(__VA_ARGS__, 32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0)
#define MX_MAP_CAT_(a, b) a##b
#define MX_MAP_CAT(a, b) MX_MAP_CAT_(a, b)
// &Type::a, &Type::b, ... for the members named (at most 32)
#define MX_MAP_POINTERS(Type, ...) MX_MAP_CAT(MX_MAP_PTR_, MX_MAP_COUNT(Type, __VA_ARGS__))(Type, __VA_ARGS__)

// in the struct, after its members: MX_MAP_FIELDS(Node, state, since, ...) with every member once. mapFieldRefs() binds
// each member to a reference that may change it, which a bit-field refuses; mapFieldPointers() names each member by
// its member pointer, so that the build sees a member named twice (everyFieldListed)
#define MX_MAP_FIELDS(Type, ...)                                                                                      \
    static constexpr auto mapFieldPointers() { return std::make_tuple(MX_MAP_POINTERS(Type, __VA_ARGS__)); }          \
    auto mapFieldRefs() { return std::tie(__VA_ARGS__); }                                                             \
    auto fields() const { return ::mx::mapfields::readOnly(const_cast<Type *>(this)->mapFieldRefs()); }              \
    friend bool operator==(const Type &a, const Type &b) { return ::mx::sameFields(a, b); }                           \
    friend bool operator!=(const Type &a, const Type &b) { return !(a == b); }

// a struct that can be a MapDetail: a plain struct with MX_MAP_FIELDS
template<class T>
inline constexpr bool isMapPart = std::is_class_v<T> && std::is_aggregate_v<T> && mapfields::Listed<T>::value;

class MapDetail;
namespace mapfields {
// the limits inside a part (clampToLimits): over() only reads, cut() cuts what is over them. A member of another
// class than these has its own two beside it, found by its namespace: bool mapOverLimits(const X &) and
// void mapCutToLimits(X &) (MapReason has them); a member of a type with neither stops the build
template<class T>
inline constexpr bool ownLimits = std::is_class_v<T> && !isMapPart<T> && !std::is_same_v<T, MapDetail>;
inline bool over(const QString &s) { return !isMapText(s); }   // too long, or against the rule of mapText()
inline bool over(const QByteArray &b) { return b.size() > kMapMaxBytes; }
template<class D, std::enable_if_t<std::is_same_v<D, MapDetail>, int> = 0>
bool over(const D &d);                         // a template: no other class becomes a MapDetail on the way
template<class T, std::enable_if_t<ownLimits<T>, int> = 0>
bool over(const T &x) { return mapOverLimits(x); }
template<class T, std::enable_if_t<std::is_arithmetic_v<T> || std::is_enum_v<T>, int> = 0>
constexpr bool over(const T &) { return false; }
template<class T, std::size_t N>
bool over(const std::array<T, N> &a);
template<class T>
bool over(const QList<T> &l);
template<class T, std::enable_if_t<isMapPart<T>, int> = 0>
bool over(const T &part);

void cut(QString &s);
inline void cut(QByteArray &b) { if (over(b)) b.truncate(kMapMaxBytes); }
template<class D, std::enable_if_t<std::is_same_v<D, MapDetail>, int> = 0>
void cut(D &d);
template<class T, std::enable_if_t<ownLimits<T>, int> = 0>
void cut(T &x) { mapCutToLimits(x); }
template<class T, std::enable_if_t<std::is_arithmetic_v<T> || std::is_enum_v<T>, int> = 0>
constexpr void cut(T &) {}
template<class T, std::size_t N>
void cut(std::array<T, N> &a);
template<class T>
void cut(QList<T> &l);
template<class T, std::enable_if_t<isMapPart<T>, int> = 0>
void cut(T &part);
} // namespace mapfields

class MapDetail {
public:
    MapDetail() = default;
    template<class T, std::enable_if_t<std::is_class_v<std::decay_t<T>> && !std::is_same_v<std::decay_t<T>, MapDetail>, int> = 0>
    MapDetail(T &&part) : m_held(std::make_shared<Held<std::decay_t<T>>>(std::forward<T>(part)))
    {
        static_assert(isMapPart<std::decay_t<T>>, "only a plain struct with MX_MAP_FIELDS is a MapDetail");
    }

    bool isEmpty() const { return !m_held; }
    // the struct, when this holds one of type T; else null. Not of a temporary (a map returned by value), whose part
    // may go with it before the pointer is read: name the map first. `hub.map(m).detail.get<kadmap::Figures>()` stops
    // the build (GCC 15): "error: use of deleted function 'const T* mx::MapDetail::get() const && [with T =
    // mx::kadmap::Figures]'"; partOf<T>() of a temporary: "use of deleted function 'const T& mx::partOf(const
    // MapDetail&&)'". The tree has no test that a file does not build, so this is the record of it
    template<class T>
    const T *get() const &
    {
        static_assert(isMapPart<T>, "only a struct with MX_MAP_FIELDS is a MapDetail");
        return m_held && m_held->key == keyOf<T>() ? &static_cast<const Held<T> &>(*m_held).part : nullptr;
    }
    // the struct to change in place, for code that builds a map step by step: copied first when it is shared;
    // an empty one becomes T{}. One of another type is a fault of the caller: it is replaced by T{}. As every change of
    // an object, on one thread at a time: copies of it may be read and dropped on other threads meanwhile
    template<class T>
    T &edit()
    {
        static_assert(isMapPart<T>, "only a struct with MX_MAP_FIELDS is a MapDetail");
        Q_ASSERT(!m_held || m_held->key == keyOf<T>());
        if (!m_held || m_held->key != keyOf<T>())
            m_held = std::make_shared<Held<T>>(T{});
        else if (m_held.use_count() > 1)
            m_held = std::make_shared<Held<T>>(static_cast<const Held<T> &>(*m_held).part);
        else
            // the only owner: another thread that held a copy has dropped it. use_count() reads the count without
            // order; the fence orders that thread's last reads of the part before the writes that follow here
            std::atomic_thread_fence(std::memory_order_acquire);
        return static_cast<Held<T> &>(*m_held).part;
    }

    template<class T>
    const T *get() const && = delete;

    friend bool operator==(const MapDetail &a, const MapDetail &b)
    {
        return a.m_held == b.m_held || (a.m_held && b.m_held && a.m_held->key == b.m_held->key && a.m_held->same(*b.m_held));
    }
    friend bool operator!=(const MapDetail &a, const MapDetail &b) { return !(a == b); }

    // a text, byte array or list of the part is over the limits (mx/map_limits.h)
    bool overLimits() const { return m_held && m_held->over(); }
    // the part cut to the limits; a copy, so that whoever shares it keeps it whole
    void cutToLimits()
    {
        if (overLimits()) m_held = m_held->cut();
    }

private:
    using Key = const void *;
    template<class T>
    static Key keyOf()
    {
        // one per type in the program (every library of OctoMX is a static one). Written to by nobody, but not const:
        // a linker that folds identical read-only data (lld /OPT:ICF, MSVC /OPT:ICF) would give every type one key, and
        // get<T>() would hand out a part of another type. tst_network_map's row everyTypeHasAKeyOfItsOwn checks it
        static char key;
        return &key;
    }
    struct Base {
        explicit Base(Key k) : key(k) {}
        virtual ~Base() = default;
        virtual bool same(const Base &other) const = 0;   // other has the same key
        virtual bool over() const = 0;
        virtual std::shared_ptr<Base> cut() const = 0;
        const Key key;
    };
    template<class T>
    struct Held final : Base {
        static_assert(isMapPart<T>, "only a plain struct with MX_MAP_FIELDS is a MapDetail");
        static_assert(everyFieldListed<T>());   // here, so that a part nobody compares by hand is checked too
        explicit Held(T p) : Base(keyOf<T>()), part(std::move(p)) {}
        bool same(const Base &other) const override { return part == static_cast<const Held &>(other).part; }
        bool over() const override { return mapfields::over(part); }
        std::shared_ptr<Base> cut() const override
        {
            auto c = std::make_shared<Held>(part);
            mapfields::cut(c->part);
            return c;
        }
        T part;
    };
    std::shared_ptr<Base> m_held;   // never changed while shared: edit() copies first
};

// the part when `d` holds a T, else a T of defaults: for a view that shows the values of a part without a test
template<class T>
const T &partOf(const MapDetail &d)
{
    static_assert(isMapPart<T>, "only a struct with MX_MAP_FIELDS is a MapDetail");
    if (const T *p = d.get<T>()) return *p;
    static const T none{};
    return none;
}
// not of a temporary: the reference would outlive it (as get<T>())
template<class T>
const T &partOf(const MapDetail &&d) = delete;

namespace mapfields {
template<class D, std::enable_if_t<std::is_same_v<D, MapDetail>, int>>
bool over(const D &d)
{
    return d.overLimits();
}
template<class T, std::size_t N>
bool over(const std::array<T, N> &a)
{
    for (const T &x : a)
        if (over(x)) return true;
    return false;
}
template<class T>
bool over(const QList<T> &l)
{
    if (l.size() > kMapMaxList) return true;
    for (const T &x : l)
        if (over(x)) return true;
    return false;
}
template<class T, std::enable_if_t<isMapPart<T>, int>>
bool over(const T &part)
{
    return std::apply([](const auto &...f) { return (over(f) || ...); }, part.fields());
}

inline void cut(QString &s)
{
    if (over(s)) s = mapText(s);
}
template<class D, std::enable_if_t<std::is_same_v<D, MapDetail>, int>>
void cut(D &d)
{
    d.cutToLimits();
}
template<class T, std::size_t N>
void cut(std::array<T, N> &a)
{
    for (T &x : a) cut(x);
}
template<class T>
void cut(QList<T> &l)
{
    if (!over(l)) return;                      // a list within the limits is not detached
    if (l.size() > kMapMaxList) l.resize(kMapMaxList);
    for (T &x : l) cut(x);
}
template<class T, std::enable_if_t<isMapPart<T>, int>>
void cut(T &part)
{
    std::apply([](auto &...f) { (cut(f), ...); }, part.mapFieldRefs());
}
} // namespace mapfields

} // namespace mx
