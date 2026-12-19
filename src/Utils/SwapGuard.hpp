#pragma once

#include <memory>
#include <mutex>
#include <utility>

namespace wallpaper
{
// Owns an object that one thread replaces while another thread borrows it.
//
// The owning thread keeps using operator->/get() without a lock (it is the
// only one that replaces, so the pointer cannot change under it). Any other
// thread must go through with(), which holds the lock for the whole call, so
// replace() cannot destroy the object while the callback is still using it.
template<typename T>
class SwapGuard {
public:
    SwapGuard() = default;
    explicit SwapGuard(std::unique_ptr<T> p): m_ptr(std::move(p)) {}
    SwapGuard(const SwapGuard&)            = delete;
    SwapGuard& operator=(const SwapGuard&) = delete;

    // Owner-thread access only.
    T*       get() const { return m_ptr.get(); }
    T*       operator->() const { return m_ptr.get(); }
    T&       operator*() const { return *m_ptr; }
    explicit operator bool() const { return m_ptr != nullptr; }

    // Owner-thread. True when an object is held and pred(T&) accepts it. Lets
    // the owner skip a replace() that would throw away a healthy object.
    template<typename P>
    bool holdsMatching(P&& pred) const {
        return m_ptr && pred(*m_ptr);
    }

    // Any thread. Runs f(T&) under the lock; returns false without calling f
    // when nothing is held.
    template<typename F>
    bool with(F&& f) const {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (! m_ptr) return false;
        f(*m_ptr);
        return true;
    }

    // Owner thread. Calls retire(old) while still holding the lock (so a
    // teardown step such as destroy() is covered too), installs the new
    // object, then destroys the old one, all before another thread can
    // borrow either.
    template<typename F>
    void replace(std::unique_ptr<T> next, F&& retire) {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_ptr) retire(*m_ptr);
        m_ptr = std::move(next);
    }
    void replace(std::unique_ptr<T> next) {
        replace(std::move(next), [](T&) {
        });
    }

private:
    mutable std::mutex m_mutex;
    std::unique_ptr<T> m_ptr;
};

// True when the guard holds no initialised object, i.e. a repeated init request
// must build a renderer. An initialised one is kept: replacing it would drop a
// device that the current scene still holds resources on.
template<typename T>
bool needsFreshInit(const SwapGuard<T>& g) {
    return ! g.holdsMatching([](T& r) {
        return r.inited();
    });
}
} // namespace wallpaper
