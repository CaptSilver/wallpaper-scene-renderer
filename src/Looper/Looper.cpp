#include "Looper.hpp"
#include <pthread.h>
#include <algorithm>
#include <exception>

#include "Core/Visitors.hpp"
#include "Utils/Logging.h"

#include <cassert>

using namespace wallpaper::looper;

using Lock = std::unique_lock<std::mutex>;

void Looper::setName(std::string_view name) { m_name.assign(name); }

const std::string_view Looper::name() const { return m_name; }

Looper::Looper() {}
Looper::~Looper() { stop(); }

Looper::TestHook Looper::testHook_workerLockedRef;
Looper::TestHook Looper::testHook_workerAboutToExit;

Looper::TestHook& Looper::TestHook::operator=(Fn fn) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_fn = std::move(fn);
    m_armed.store(static_cast<bool>(m_fn), std::memory_order_release);
    return *this;
}

void Looper::TestHook::operator()(std::string_view looperName) {
    if (! m_armed.load(std::memory_order_acquire)) return;
    // Held across the call so a test clearing the hook cannot return while
    // a worker is still running the test's lambda.
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_fn) m_fn(looperName);
}

bool Looper::loop() {
    MessageWrapper msg;
    {
        Lock lock(m_mutex);
        if (! m_running) return false;
        if (m_msg_queue.empty()) {
            m_condition.wait(lock);
            return true;
        }
        msg = *m_msg_queue.begin();
        m_msg_queue.erase(m_msg_queue.begin());
    }
    // The render/parse path runs entirely inside deliver().  An uncaught
    // exception escaping here would unwind out of the worker std::thread and
    // call std::terminate(), taking down plasmashell with the wallpaper.  Log
    // and continue so a single malformed scene degrades gracefully.  Mirrors
    // the catch idioms in SceneWallpaper.cpp.
    try {
        msg.msg->deliver();
        if (msg.msg->cleanAfterDeliver()) {
            msg.msg->cleanContent();
        }
    } catch (const std::exception& e) {
        LOG_ERROR("looper '%s' deliver threw: %s", m_name.c_str(), e.what());
    } catch (...) {
        LOG_ERROR("looper '%s' deliver threw (non-std exception)", m_name.c_str());
    }
    return true;
}

status_t Looper::start() {
    Lock lock(m_mutex);
    if (m_running) return status_t::INVALID_OPERATION;
    // Mark running HERE, not from inside the worker.  stop() and a second start()
    // must observe a started looper the instant start() returns.  While the worker
    // owned this flag, a stop() (or ~Looper) that landed before the worker was
    // first scheduled read false, returned without swapping or joining m_thread,
    // and left a joinable std::thread for the destructor — std::terminate, on
    // plasmashell's GUI thread.  Setting it before the thread is constructed also
    // keeps the worker's own loop condition from reading false and exiting at once.
    m_running = true;
    // The worker holds only a weak_ptr so the owner can drop its last reference
    // while the thread runs; each iteration below re-locks it and exits when that fails.
    std::weak_ptr<Looper> wlooper = shared_from_this();
    m_thread                      = std::thread(
        [](std::weak_ptr<Looper> wlooper) {
            std::string name;
            {
                // lock() returns null when the owner dropped its last reference
                // before this thread was first scheduled — the ordinary shape when
                // ~MainHandler destroys a looper right after start().  ~Looper is
                // already running at that point, so there is nothing to loop over;
                // dereferencing the null was a segfault on the worker thread.
                auto self = wlooper.lock();
                if (! self) return;
                name = self->name();
                pthread_setname_np(pthread_self(), WorkerThreadName(name).c_str());
                LOG_INFO("%s looper started", name.c_str());
                testHook_workerLockedRef(name);
            }
            // Re-lock into a fresh strong reference every iteration instead of
            // keeping a raw pointer from one lock() call: the old code let the
            // shared_ptr above go out of scope and then kept dereferencing a
            // raw pointer copied out of it. If the owner had dropped its own
            // last reference while this thread was the only other one holding
            // it, that shared_ptr's destructor was the one taking the refcount
            // to zero, so it ran ~Looper() right there and freed the object
            // the raw pointer still pointed to — a heap-use-after-free on this
            // same thread. Locking fresh every iteration means the object can
            // only go away between iterations, once nothing here still holds
            // it, and the next lock() then simply comes back null.
            //
            // Top-level guard: loop() already catches per-message throws, but keep
            // a final net so the worker thread can never escape into std::terminate
            // (which would crash plasmashell).  Let the thread exit cleanly instead.
            try {
                while (true) {
                    auto self = wlooper.lock();
                    if (! self) break;
                    testHook_workerLockedRef(name);
                    if (! self->m_running) break;
                    if (! self->loop()) break;
                }
            } catch (const std::exception& e) {
                LOG_ERROR("%s looper thread threw: %s", name.c_str(), e.what());
            } catch (...) {
                LOG_ERROR("%s looper thread threw (non-std exception)", name.c_str());
            }
            LOG_INFO("%s looper stopped", name.c_str());
            // Last statement before the OS thread function returns. On the
            // self-stop path (stop() detaches this same thread, above) this
            // is the only way anything else finds out the thread is truly
            // done -- a detached thread can't be joined.
            testHook_workerAboutToExit(name);
        },
        wlooper);
    return status_t::OK;
}

void Looper::stop() {
    // No early-out on m_running: the flag says whether the loop should keep
    // running, not whether a thread needs joining.  Returning here skipped the
    // join and handed a joinable thread to ~Looper.  Both the never-started and
    // the already-stopped case fall out naturally below — m_thread is empty, so
    // the joinable() check is a no-op.
    std::thread thd;
    {
        Lock lock(m_mutex);
        m_thread.swap(thd);
        m_running = false;
        m_condition.notify_one();
    }
    if (thd.joinable()) {
        if (std::this_thread::get_id() == thd.get_id()) {
            LOG_INFO("detach %s looper", m_name.c_str());
            thd.detach();
        } else {
            thd.join();
        }
    }
}

void Looper::post(const std::shared_ptr<Message>& msg) {
    {
        Lock lock(m_mutex);
        m_msg_queue.insert(m_msg_queue.end(), { msg });
    }
    m_condition.notify_one();
}

handler_id Looper::registerHandler(const std::shared_ptr<Handler>& handler) {
    static std::atomic<handler_id> next_handle_id { 1 };
    if (handler->setID(next_handle_id++, shared_from_this())) {
        Lock lock(m_mutex);
        m_reg_handler[handler->id()] = handler;
        return handler->id();
    }
    return Handler::INVALID_HANDLER_ID;
}

void Looper::unregisterHandler(handler_id id) {
    Lock lock(m_mutex);
    if (m_reg_handler.count(id) > 0) {
        auto handle = m_reg_handler[id].lock();
        if (handle != nullptr) {
            handle->setID(id, {});
        }
        m_reg_handler.erase(id);
    }
}

Handler::Handler(): m_id(INVALID_HANDLER_ID) {}

int32_t               Handler::id() const { return m_id; }
std::weak_ptr<Looper> Handler::getLooper() const { return m_looper; };

bool Handler::setID(handler_id id, std::weak_ptr<Looper> looper) {
    handler_id iv = INVALID_HANDLER_ID;
    if (m_id.compare_exchange_weak(iv, id)) {
        m_looper = looper;
        return true;
    }
    return false;
}

void Handler::deliverMessage(const std::shared_ptr<Message>& msg) { onMessageReceived(msg); }

Message::Message(): m_what(0), m_target(Handler::INVALID_HANDLER_ID) {}
Message::Message(uint32_t what, const std::shared_ptr<Handler>& handler): m_what(what) {
    setTarget(handler);
}

uint32_t Message::what() const { return m_what; };

std::shared_ptr<Message> Message::create() {
    struct Message_sp : public Message {};
    return std::make_shared<Message_sp>();
}
std::shared_ptr<Message> Message::create(uint32_t what, const std::shared_ptr<Handler>& handler) {
    return std::shared_ptr<Message>(new Message(what, handler));
}

void Message::setTarget(const std::shared_ptr<Handler>& handler) {
    if (handler == nullptr) {
        m_target = Handler::INVALID_HANDLER_ID;
        m_handler.reset();
        m_looper.reset();
    } else {
        m_target  = handler->id();
        m_handler = handler;              // weak
        m_looper  = handler->getLooper(); // weak
    }
}

void Message::setWhat(uint32_t what) { m_what = what; }

status_t Message::post() {
    auto looper = m_looper.lock();
    if (looper != nullptr) {
        looper->post(shared_from_this());
        return status_t::OK;
    }
    return status_t::NOT_FOUND;
}

void Message::deliver() {
    auto handler = m_handler.lock();
    if (handler != nullptr) {
        handler->deliverMessage(shared_from_this());
    }
}

void Message::Item::setName(std::string_view name) { this->name.assign(name); }

int32_t Message::countEntries() const { return m_num_items; }

const Message::Item* Message::getEntryAt(int32_t index) const {
    if (index < 0 || index >= m_num_items || index >= MaxNumItems) return nullptr;
    return &m_items[(size_t)index];
}

template<typename T>
const Message::Item* Message::findItem(std::string_view name) const {
    auto end = m_items.begin() + m_num_items;
    auto it  = std::find_if(m_items.begin(), end, [name](const Item& item) {
        bool ok = item.name == name && std::holds_alternative<T>(item.value);
        return ok;
    });
    return it != end ? &*it : nullptr;
}

Message::Item* Message::allocateItem(std::string_view name) {
    Item* item { nullptr };
    if (m_num_items >= MaxNumItems) return item;
    auto end = m_items.begin() + m_num_items;
    auto it  = std::find_if(m_items.begin(), end, [name](const Item& item) {
        return item.name == name;
    });
    item     = &*it;
    if (it == end) {
        item->name.assign(name);
        m_num_items++;
    }

    return item;
}

#define BASIC_TYPE(NAME, TYPENAME)                                           \
    bool Message::set##NAME(std::string_view name, TYPENAME value) {         \
        Item* item = allocateItem(name);                                     \
        if (item == nullptr) return false;                                   \
                                                                             \
        item->value = value;                                                 \
        return true;                                                         \
    }                                                                        \
                                                                             \
    bool Message::find##NAME(std::string_view name, TYPENAME* value) const { \
        const Item* item = findItem<TYPENAME>(name);                         \
        if (item) {                                                          \
            auto* iv = std::get_if<TYPENAME>(&(item->value));                \
            if (iv == nullptr) return false;                                 \
            *value = *iv;                                                    \
            return true;                                                     \
        }                                                                    \
        return false;                                                        \
    }

BASIC_TYPE(Bool, bool)
BASIC_TYPE(Int32, int32_t)
BASIC_TYPE(Float, float)
BASIC_TYPE(String, std::string)

bool Message::setObject(std::string_view name, const std::shared_ptr<void>& value) {
    Item* item = allocateItem(name);
    if (item == nullptr) return false;
    item->value = value;
    return true;
}

template const Message::Item* Message::findItem<std::shared_ptr<void>>(std::string_view) const;

bool Message::cleanAfterDeliver() const { return m_clean_after_dliver; }
void Message::setCleanAfterDeliver(bool v) { m_clean_after_dliver = v; };
void Message::cleanContent() { m_items.fill({}); }
