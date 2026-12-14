#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include <pthread.h>

namespace wek::qml_helper
{

// Drops the last reference to objects on one background thread, in the order
// they were handed over.
//
// A SceneWallpaper's destructor stops its looper threads, persists the
// pipeline cache, destroys the Vulkan device and closes the audio device --
// 200-460 ms measured on an Intel laptop.  Its last reference normally goes
// away in ~TextureNode, which Qt runs on the scenegraph render thread during
// the sync phase, with the GUI thread blocked; every plasmashell window
// (panels included) froze for that long on each wallpaper switch.  Handing
// the reference to this thread moves that work off both.
//
// A destructor can also block for good: vkDeviceWaitIdle has no timeout, so a
// GPU that never answers parks the teardown thread inside the driver.  Run
// inline, that one teardown would hold up every scene queued behind it, and
// each of those would keep rendering while it waited.  So each teardown runs
// on its own short-lived thread, and one that overruns teardownTimeout is
// left running (it owns the object and is still inside its destructor, so
// nothing else touches it) while the queue moves on.
//
// The destructor drains the queue before returning, but gives up on a worker
// that has not exited within shutdownTimeout instead of hanging process exit.
template<typename T>
class BackgroundReleaser {
public:
    struct Options {
        std::string threadName;
        // Longer than the 3 x 10 s frame-fence wait an in-flight draw may
        // legitimately sit in, so a healthy but starved teardown is not
        // reported as stuck.
        std::chrono::milliseconds teardownTimeout { std::chrono::seconds(60) };
        std::chrono::milliseconds shutdownTimeout { std::chrono::seconds(10) };
        // Runs on the calling thread when release() holds the only reference,
        // before the object is queued.  Lets a scene stop rendering while it
        // waits its turn.
        std::function<void(T&)> onSoleOwner;
        // Runs on the reaper thread each time a teardown overruns.
        std::function<void()> onOverdue;
        // Starts the thread that runs one teardown.  Defaults to a plain
        // std::thread; replaceable so a test can make thread creation fail.
        std::function<std::thread(std::function<void()>)> spawnThread;
    };

    explicit BackgroundReleaser(std::string threadName = {})
        : BackgroundReleaser(withName(std::move(threadName))) {}

    explicit BackgroundReleaser(Options options): m_state(std::make_shared<State>()) {
        m_state->opts = std::move(options);
        // The thread owns a share of the state, so a thread the destructor
        // abandons never touches a destroyed releaser.
        m_thread = std::thread([state = m_state] {
            run(*state);
        });
    }

    BackgroundReleaser(const BackgroundReleaser&)            = delete;
    BackgroundReleaser& operator=(const BackgroundReleaser&) = delete;

    ~BackgroundReleaser() {
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            m_state->stop = true;
        }
        m_state->cv.notify_all();
        std::unique_lock<std::mutex> lock(m_state->mutex);
        const bool exited = m_state->cv.wait_for(lock, m_state->opts.shutdownTimeout, [this] {
            return m_state->exited;
        });
        lock.unlock();
        if (exited)
            m_thread.join();
        else
            m_thread.detach();
    }

    // Takes the reference; the object is destroyed on a background thread
    // if this was the last one.  Null is ignored.
    void release(std::shared_ptr<T>&& obj) {
        if (! obj) return;
        // Only when nobody else holds it: a scene's node can die while the
        // item keeps the same scene on screen, and nothing would resume it.
        if (m_state->opts.onSoleOwner && obj.use_count() == 1) m_state->opts.onSoleOwner(*obj);
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            m_state->queue.push_back(std::move(obj));
        }
        m_state->cv.notify_all();
    }

    // Teardowns that overran teardownTimeout and were left running.
    std::size_t overdueCount() const {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->overdue;
    }

private:
    static Options withName(std::string name) {
        Options o;
        o.threadName = std::move(name);
        return o;
    }

    struct Job {
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    done { false };
    };

    struct State {
        Options                        opts;
        mutable std::mutex             mutex;
        std::condition_variable        cv;
        std::deque<std::shared_ptr<T>> queue;
        bool                           stop { false };
        bool                           exited { false };
        std::size_t                    overdue { 0 };
    };

    static void run(State& st) {
        // Linux caps thread names at 15 characters.
        if (! st.opts.threadName.empty())
            pthread_setname_np(pthread_self(), st.opts.threadName.substr(0, 15).c_str());
        std::unique_lock<std::mutex> lock(st.mutex);
        while (true) {
            st.cv.wait(lock, [&st] {
                return st.stop || ! st.queue.empty();
            });
            if (st.queue.empty()) break; // stopping, and everything is released
            std::shared_ptr<T> obj = std::move(st.queue.front());
            st.queue.pop_front();
            lock.unlock();
            const bool finished = teardown(std::move(obj), st.opts);
            lock.lock();
            if (! finished) {
                st.overdue++;
                if (st.opts.onOverdue) {
                    lock.unlock();
                    st.opts.onOverdue();
                    lock.lock();
                }
            }
        }
        st.exited = true;
        st.cv.notify_all();
    }

    // The slow part.  Returns false if the destructor was still running when
    // the timeout hit; the thread is then detached and finishes on its own.
    static bool teardown(std::shared_ptr<T> obj, const Options& opts) {
        auto job = std::make_shared<Job>();
        // Shared so that, if the thread cannot be created, the object is still
        // here to destroy inline instead of dying inside the failed constructor.
        auto        holder = std::make_shared<std::shared_ptr<T>>(std::move(obj));
        std::thread worker;
        try {
            auto body = [job, holder] {
                pthread_setname_np(pthread_self(), "wek:teardown");
                holder->reset();
                {
                    std::lock_guard<std::mutex> lock(job->mutex);
                    job->done = true;
                }
                job->cv.notify_all();
            };
            worker =
                opts.spawnThread ? opts.spawnThread(std::move(body)) : std::thread(std::move(body));
        } catch (const std::system_error&) {
            // Out of threads or memory -- the state this class exists to
            // survive.  An uncaught throw would terminate the whole process,
            // so give up the timeout protection for this one object and tear
            // it down on the reaper.
            holder->reset();
            return true;
        }
        std::unique_lock<std::mutex> lock(job->mutex);
        const bool finished = job->cv.wait_for(lock, opts.teardownTimeout, [&job] {
            return job->done;
        });
        lock.unlock();
        if (finished)
            worker.join();
        else
            worker.detach();
        return finished;
    }

    std::shared_ptr<State> m_state;
    std::thread            m_thread; // last: constructed after the state exists
};

} // namespace wek::qml_helper
