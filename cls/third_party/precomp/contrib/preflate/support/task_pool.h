/* Synchronous TaskPool.

   addTask runs the callable on the calling thread and returns an already
   completed InlineFuture. There is no worker, no join in the destructor,
   and no dependency on <thread>, <mutex>, <future>, or <condition_variable>.
   That keeps the MinGW win32 thread model happy and avoids the Windows
   loader lock when a CLS plugin is unloaded.
*/
#ifndef TASK_POOL_H
#define TASK_POOL_H

#include <functional>
#include <memory>
#include <utility>

template <class T>
class InlineFuture {
public:
    InlineFuture() {}
    explicit InlineFuture(T value) : value_(std::move(value)) {}
    T get() { return std::move(value_); }

private:
    T value_;
};

class TaskPool {
public:
    TaskPool() {}
    ~TaskPool() {}

    template <class F, class... Args>
    auto addTask(F&& fn, Args&&... args)
        -> InlineFuture<decltype(std::forward<F>(fn)(std::forward<Args>(args)...))> {
        auto result = std::forward<F>(fn)(std::forward<Args>(args)...);
        return InlineFuture<decltype(result)>(std::move(result));
    }

    size_t extraThreadCount() const { return 0; }
};

extern TaskPool globalTaskPool;

#endif
