#include "core/tasks.h"

#include <exception>
#include <future>
#include <utility>

void TasksPost(Tasks& tasks, Task task)
{
    {
        std::scoped_lock lock(tasks.mutex);
        tasks.queue.push_back(std::move(task));
    }
    if (tasks.wake)
    {
        tasks.wake();
    }
}

void TasksRunOnMainBlocking(Tasks& tasks, App& app, Task task)
{
    if (std::this_thread::get_id() == tasks.main_thread)
    {
        task(app);
        return;
    }
    std::promise<void> done;
    auto result = done.get_future();
    TasksPost(tasks, [&task, done = std::move(done)](App& a) mutable
    {
        try
        {
            task(a);
            done.set_value();
        }
        catch (...)
        {
            done.set_exception(std::current_exception());
        }
    });
    result.get();
}

void TasksDrain(Tasks& tasks, App& app)
{
    std::vector<Task> batch;
    {
        std::scoped_lock lock(tasks.mutex);
        batch.swap(tasks.queue);
    }
    for (auto& task : batch)
    {
        task(app);
    }
}
