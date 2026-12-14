#pragma once
#include <memory>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <string>
#include <thread>
#include <list>
#include <map>
#include <string_view>
#include <variant>
#include <array>

#include "Core/Visitors.hpp"
#include "Core/NoCopyMove.hpp"

namespace wallpaper
{
namespace looper
{

enum class status_t
{
    OK                = 0,
    INVALID_OPERATION = -ENOSYS,
    NOT_FOUND         = -ENOENT,
    NO_MEM            = -ENOMEM,
    BUSY              = -EBUSY
};
using handler_id = int32_t;
class Handler;
class Message;

// OS-level name for a looper's worker thread: "wek:" + the looper name, cut
// to the 15 characters Linux allows.  Named threads let `top -H`, perf and gdb
// attribute plasmashell's CPU time to the wallpaper instead of a wall of
// anonymous "plasmashell" threads.
inline std::string WorkerThreadName(std::string_view looperName) {
    std::string name = "wek:";
    name += looperName;
    return name.substr(0, 15);
}

class Looper : NoCopy, public std::enable_shared_from_this<Looper> {
public:
    Looper();
    ~Looper();

    handler_id             registerHandler(const std::shared_ptr<Handler>&);
    void                   unregisterHandler(handler_id id);
    status_t               start();
    void                   stop();
    void                   post(const std::shared_ptr<Message>&);
    const std::string_view name() const;
    void                   setName(std::string_view);

    // A test-only callback the worker thread runs at a fixed point. Loopers
    // from earlier tests can still be running when a test installs or clears
    // one: a worker that dropped the last reference detaches itself, so
    // nothing waits for it to finish. Assignment and calls are therefore
    // serialized (clearing waits out a call in progress), and the callback
    // gets the looper's name so a test reacts only to its own worker.
    class TestHook {
    public:
        using Fn = std::function<void(std::string_view looperName)>;
        TestHook& operator=(Fn fn);
        void      operator()(std::string_view looperName);

    private:
        // Production never arms a hook; this lets the worker skip the lock.
        std::atomic<bool> m_armed { false };
        std::mutex        m_mutex;
        Fn                m_fn;
    };

    // Test-only synchronization seam. The worker thread calls this (if set)
    // right after it has locked its own strong reference to `this`, before
    // doing anything else with it. Null in production, so it costs one
    // predictable branch. Tests use it to pause the worker while it is the
    // only thing keeping the Looper alive, drop the owner's reference from
    // outside, and resume -- turning a lifetime race that used to reproduce
    // by chance into one that reproduces on demand.
    static TestHook testHook_workerLockedRef;

    // Test-only synchronization seam, called as the very last thing the
    // worker thread does before its function returns. When the worker itself
    // drops the last reference (self-stop -> detach(), see stop()), nothing
    // else can join it -- there is no thread left to wait on. A test that
    // needs to know the OS thread has actually finished (not just that it
    // will "probably" be done after some sleep) waits on this instead. Null
    // in production.
    static TestHook testHook_workerAboutToExit;

private:
    struct MessageWrapper {
        std::shared_ptr<Message> msg;
    };
    bool loop();

    // Atomic: written by start()/stop() on the owning thread and read by the
    // worker's loop condition, so a plain bool was a data race as well as a
    // visibility problem.
    std::atomic<bool>       m_running { false };
    std::string             m_name { "unknown" };
    std::mutex              m_mutex;
    std::condition_variable m_condition;

    std::thread                                  m_thread;
    std::list<MessageWrapper>                    m_msg_queue;
    std::map<handler_id, std::weak_ptr<Handler>> m_reg_handler;
};

class Handler : NoCopy, public std::enable_shared_from_this<Handler> {
public:
    const static handler_id INVALID_HANDLER_ID = 0;
    Handler();
    virtual ~Handler() = default;

    handler_id            id() const;
    std::weak_ptr<Looper> getLooper() const;

protected:
    virtual void onMessageReceived(const std::shared_ptr<Message>&) = 0;

private:
    friend class Looper;
    friend class Message;

    // compare and set
    bool setID(handler_id id, std::weak_ptr<Looper> looper);

    void deliverMessage(const std::shared_ptr<Message>& msg);

    std::atomic<handler_id> m_id;
    std::weak_ptr<Looper>   m_looper;
};

class Message : public std::enable_shared_from_this<Message> {
private:
    Message();
    Message(uint32_t what, const std::shared_ptr<Handler>&);
    friend class Looper;

public:
    static std::shared_ptr<Message> create();
    static std::shared_ptr<Message> create(uint32_t what, const std::shared_ptr<Handler>&);
    uint32_t                        what() const;
    void                            setTarget(const std::shared_ptr<Handler>&);
    void                            setWhat(uint32_t);
    status_t                        post();
    // status_t postAndWaitResponse(const std::shared_ptr<Message>&);

private:
    std::weak_ptr<Handler> m_handler;
    std::weak_ptr<Looper>  m_looper;

    uint32_t   m_what;
    handler_id m_target;

    void deliver();

public:
    using ItemValue =
        std::variant<bool, int32_t, float, std::string, std::shared_ptr<void>, visitor::NoType>;

    struct Item {
        ItemValue   value { visitor::NoType() };
        std::string name;
        void        setName(std::string_view name);
    };

    int32_t     countEntries() const;
    const Item* getEntryAt(int32_t index) const;

    bool setBool(std::string_view, bool);
    bool setInt32(std::string_view, int32_t);
    bool setFloat(std::string_view, float);
    bool setString(std::string_view, std::string);

    bool findBool(std::string_view, bool*) const;
    bool findInt32(std::string_view, int32_t*) const;
    bool findFloat(std::string_view, float*) const;
    bool findString(std::string_view, std::string*) const;

    bool setObject(std::string_view name, const std::shared_ptr<void>&);

    template<typename T>
    bool findObject(std::string_view name, std::shared_ptr<T>* value) const {
        const Item* item = findItem<std::shared_ptr<void>>(name);
        if (item) {
            auto* iv = std::get_if<std::shared_ptr<void>>(&(item->value));
            if (iv == nullptr) return false;
            *value = *(reinterpret_cast<const std::shared_ptr<T>*>(iv));
            return true;
        }
        return false;
    }

    bool cleanAfterDeliver() const;
    void setCleanAfterDeliver(bool v);
    void cleanContent();

private:
    template<typename T>
    const Item* findItem(std::string_view name) const;
    Item*       allocateItem(std::string_view name);

    constexpr static int32_t      MaxNumItems = 64;
    std::array<Item, MaxNumItems> m_items;
    int32_t                       m_num_items { 0 };
    bool                          m_clean_after_dliver { false };
};

} // namespace looper
} // namespace wallpaper
