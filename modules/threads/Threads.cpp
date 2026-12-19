// threads 原生模块：基于共享无状态消息传递与独立工作 VM 实现多线程（Start、Post、Pump、Join）。
#include <Feather/NativeModule.h>

#include <cmath>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#undef GetMessage
#elif defined(__APPLE__)
#include <pthread.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Feather
{
namespace
{

constexpr NativeModuleGuid ThreadsGuid{
    {0x82, 0x34, 0x68, 0x3d, 0x70, 0x2e, 0x4d, 0xf5, 0xa6, 0x87, 0xc4, 0xe8, 0x54, 0x28, 0x9f, 0xb1}};

void Check(const Value& Result)
{
    if (!Result.IsError())
        return;
    const auto* Failure = dynamic_cast<const ErrorObject*>(Result.AsObject());
    throw std::runtime_error(Failure ? Failure->GetMessage() : "unknown language error");
}

using ThreadIdentifier = std::uint64_t;
// Feather 数值需能无损表示线程 ID（包括跨线程序列化之后）。
constexpr ThreadIdentifier MaxThreadId = (ThreadIdentifier{1} << 53) - 1;

ThreadIdentifier NativeThreadId()
{
    ThreadIdentifier Id = 0;
#ifdef _WIN32
    Id = GetCurrentThreadId();
#elif defined(__APPLE__)
    if (pthread_threadid_np(nullptr, &Id) != 0)
        Id = 0;
#elif defined(__linux__)
    const auto Tid = syscall(SYS_gettid);
    if (Tid > 0)
        Id = static_cast<ThreadIdentifier>(Tid);
#endif
    if (Id == 0 || Id > MaxThreadId)
        throw std::runtime_error("cannot represent the native thread ID as a Feather number");
    return Id;
}

ThreadIdentifier ThreadId(const Value& Input)
{
    if (!Input.IsNumeric())
        throw std::invalid_argument("expected a thread ID");
    auto Number = Input.AsNumber();
    if (!std::isfinite(Number) || Number <= 0 || Number > static_cast<double>(MaxThreadId) ||
        std::trunc(Number) != Number)
        throw std::invalid_argument("expected a thread ID");
    return static_cast<ThreadIdentifier>(Number);
}

// 跨线程投递的消息载荷：目标脚本函数地址及序列化后的参数字节流。
struct Message
{
    ScriptFunctionAddress Function;
    std::vector<std::uint8_t> Arguments;
};

// 单个线程（主线程或工作线程）的邮箱队列、工作线程对象及异常/关闭状态。
struct Endpoint
{
    std::deque<Message> Queue;
    std::thread Worker;
    std::exception_ptr Failure;
    bool Registered = false;
    bool Closed = false;
    bool Retiring = false;
};

enum class Operation
{
    Start,
    Post,
    Current,
    GetMainThread,
    Pump,
    Join
};

// 管理整个 VM 宿主下的线程组：维护线程 ID 到邮箱的映射、未完成消息计数及有序停机。
struct ThreadGroup
{
    explicit ThreadGroup(NativeModuleHost& Host) : Host(Host), MainThreadId(NativeThreadId())
    {
        Endpoints.emplace(MainThreadId, std::make_unique<Endpoint>());
    }

    ~ThreadGroup()
    {
        Stop();
    }

    Value Invoke(Operation Action, NativeCallFrame& Frame)
    {
        auto& Group = *this;
        auto& Machine = Frame.Machine();
        auto Args = Frame.Arguments();
        auto CurrentId = NativeThreadId();
        auto Pack = [&](const Value& Function, std::span<const Value> Arguments) -> Message
        {
            return {Machine.GetFunctionAddress(Function), Machine.SerializeArguments(Arguments)};
        };
        switch (Action)
        {
        case Operation::Start:
            if (Args.size() != 2)
                return Value::Error("threads.Start expects a function and context");
            return Value::Number(
                static_cast<double>(Group.Start(Pack(Args[0], Args.subspan(1)), Machine.GetModulePaths())));
        case Operation::Post:
        {
            if (Args.size() < 2 || Args.size() > 3)
                return Value::Error("threads.Post expects a target thread ID, function and optional arguments");
            std::vector<Value> Elements;
            auto Arguments = Args.subspan(2);
            if (!Arguments.empty() && Arguments.front().IsScriptObject() &&
                Arguments.front().AsScriptObject()->IsArray())
            {
                Elements = Arguments.front().AsScriptObject()->ExportArrayElements();
                Arguments = Elements;
            }
            Group.Post(ThreadId(Args[0]), Pack(Args[1], Arguments));
            return Value::Bool(true);
        }
        case Operation::Current:
            if (!Args.empty())
                return Value::Error("threads.Current expects no arguments");
            return Value::Number(static_cast<double>(CurrentId));
        case Operation::GetMainThread:
            if (!Args.empty())
                return Value::Error("threads.GetMainThread expects no arguments");
            return Value::Number(static_cast<double>(Group.MainThreadId));
        case Operation::Pump:
        {
            if (CurrentId != Group.MainThreadId)
                return Value::Error("threads.Pump requires the entry thread");
            if (Args.size() != 1 || !Args[0].IsNumeric())
                return Value::Error("threads.Pump expects a message limit");
            double Limit = Args[0].AsNumber();
            if (!std::isfinite(Limit) || Limit < 0 || Limit > static_cast<double>(MaxThreadId) ||
                std::trunc(Limit) != Limit)
                return Value::Error("threads.Pump expects a nonnegative integer limit");
            return Value::Number(static_cast<double>(Group.Pump(static_cast<std::uint64_t>(Limit))));
        }
        case Operation::Join:
            if (Args.size() != 1)
                return Value::Error("threads.Join expects a worker thread ID");
            if (CurrentId != Group.MainThreadId)
                return Value::Error("threads.Join is available on the CLI entry thread");
            Group.Join(ThreadId(Args[0]));
            return Value::Bool(true);
        }
        return Value::Error("unknown threads operation");
    }

    ThreadIdentifier Start(Message Input, std::vector<std::string> ModulePaths)
    {
        std::unique_lock Lock(Mutex);
        if (Stopped)
            throw std::runtime_error("thread group is closing");
        auto Thread = std::make_unique<Endpoint>();
        Thread->Queue.push_back(std::move(Input));
        auto* Target = Thread.get();
        std::promise<ThreadIdentifier> Ready;
        auto WorkerId = Ready.get_future();
        Target->Worker = std::thread(
            [this, Target, Ready = std::move(Ready), Paths = std::move(ModulePaths)]() mutable
            {
                ThreadIdentifier Id;
                try
                {
                    Id = NativeThreadId();
                }
                catch (...)
                {
                    Ready.set_exception(std::current_exception());
                    return;
                }
                Ready.set_value(Id);
                {
                    // Start 会持有 Mutex 直至完成线程 ID 注册并计入初始消息。
                    std::lock_guard Publication(Mutex);
                    if (!Target->Registered)
                        return;
                }
                RunWorker(*Target, std::move(Paths));
                // 保持存活的 OS 线程 ID 与初始化失败状态绑定，直至主线程调用 Join 或 Stop。
                std::unique_lock Retirement(Mutex);
                Changed.wait(Retirement, [&] { return Target->Retiring; });
            });
        try
        {
            auto Id = WorkerId.get();
            auto [Slot, Inserted] = Endpoints.try_emplace(Id);
            if (!Inserted)
                throw std::runtime_error("native thread ID is already registered");
            Slot->second = std::move(Thread);
            Target->Registered = true;
            ++Pending;
            return Id;
        }
        catch (...)
        {
            Lock.unlock();
            Target->Worker.join();
            throw;
        }
    }

    void Post(ThreadIdentifier Id, Message Input)
    {
        {
            std::lock_guard Lock(Mutex);
            auto Found = Endpoints.find(Id);
            if (Stopped || Found == Endpoints.end() || Found->second->Closed)
                throw std::runtime_error("thread is unavailable: " + std::to_string(Id));
            Found->second->Queue.push_back(std::move(Input));
            ++Pending;
        }
        Changed.notify_all();
    }

    void Join(ThreadIdentifier Id)
    {
        std::unique_ptr<Endpoint> Target;
        {
            std::lock_guard Lock(Mutex);
            auto Found = Endpoints.find(Id);
            if (Id == MainThreadId || Found == Endpoints.end())
                throw std::invalid_argument("unknown worker ID");
            Target = std::move(Found->second);
            Endpoints.erase(Found);
            Target->Closed = true;
            Target->Retiring = true;
        }
        Changed.notify_all();
        if (Target->Worker.joinable())
            Target->Worker.join();
        if (Target->Failure)
            std::rethrow_exception(Target->Failure);
    }

    void Complete(Endpoint& Target, std::exception_ptr Failure, bool Abort = false)
    {
        {
            std::lock_guard Lock(Mutex);
            if (Failure && !Target.Failure)
                Target.Failure = std::move(Failure);
            --Pending;
            if (Abort)
                Close(Target);
        }
        Changed.notify_all();
    }

    void Close(Endpoint& Target)
    {
        Target.Closed = true;
        Pending -= Target.Queue.size();
        Target.Queue.clear();
    }

    // 工作线程主循环：通过宿主创建隔离的工作 VM，持续消费邮箱消息直至关闭或首条任务失败。
    void RunWorker(Endpoint& Target, std::vector<std::string> ModulePaths) noexcept
    {
        try
        {
            Host.RunWorker(std::move(ModulePaths), ThreadsGuid, this,
                           [&](NativeModuleHost& WorkerHost)
                           {
                               bool First = true;
                               for (;;)
                               {
                                   Message Input;
                                   {
                                       std::unique_lock Lock(Mutex);
                                       Changed.wait(Lock, [&] { return Target.Closed || !Target.Queue.empty(); });
                                       if (Target.Queue.empty())
                                           break;
                                       Input = std::move(Target.Queue.front());
                                       Target.Queue.pop_front();
                                   }
                                   std::exception_ptr Failure;
                                   try
                                   {
                                       Check(WorkerHost.DispatchScript(Input.Function, Input.Arguments));
                                   }
                                   catch (...)
                                   {
                                       Failure = std::current_exception();
                                   }
                                   Complete(Target, Failure, First && static_cast<bool>(Failure));
                                   First = false;
                               }
                           });
        }
        catch (...)
        {
            {
                std::lock_guard Lock(Mutex);
                if (!Target.Failure)
                    Target.Failure = std::current_exception();
                Close(Target);
            }
            Changed.notify_all();
        }
    }

    void DispatchRoot(Endpoint& Root, Message Input, bool DeferFailure)
    {
        DispatchingRoot = true;
        std::exception_ptr Failure;
        try
        {
            Check(Host.DispatchScript(Input.Function, Input.Arguments));
        }
        catch (...)
        {
            Failure = std::current_exception();
        }
        DispatchingRoot = false;
        Complete(Root, DeferFailure ? Failure : nullptr);
        if (Failure && !DeferFailure)
            std::rethrow_exception(Failure);
    }

    std::uint64_t Pump(std::uint64_t Limit)
    {
        if (DispatchingRoot)
            throw std::logic_error("threads.Pump cannot dispatch recursively");
        std::uint64_t Count = 0;
        while (Count < Limit)
        {
            Endpoint* Root;
            Message Input;
            {
                std::lock_guard Lock(Mutex);
                Root = Endpoints.at(MainThreadId).get();
                if (Root->Queue.empty())
                    break;
                Input = std::move(Root->Queue.front());
                Root->Queue.pop_front();
            }
            DispatchRoot(*Root, std::move(Input), false);
            ++Count;
        }
        return Count;
    }

    // 宿主停机阶段：排空所有待处理消息与主线程回调，随后关闭全部工作线程并汇总异常。
    void Finish()
    {
        Endpoint* Root;
        {
            std::lock_guard Lock(Mutex);
            Root = Endpoints.at(MainThreadId).get();
        }
        for (;;)
        {
            Message Input;
            {
                std::unique_lock Lock(Mutex);
                Changed.wait(Lock, [&] { return Pending == 0 || !Root->Queue.empty(); });
                if (Pending == 0)
                    break;
                Input = std::move(Root->Queue.front());
                Root->Queue.pop_front();
            }
            DispatchRoot(*Root, std::move(Input), true);
        }
        Stop();
        if (Root->Failure)
            std::rethrow_exception(Root->Failure);
        for (const auto& [Id, Thread] : Endpoints)
        {
            if (!Thread->Failure)
                continue;
            try
            {
                std::rethrow_exception(Thread->Failure);
            }
            catch (const std::exception& Failure)
            {
                throw std::runtime_error("worker " + std::to_string(Id) + ": " + Failure.what());
            }
        }
    }

    void Stop() noexcept
    {
        {
            std::lock_guard Lock(Mutex);
            if (Stopped)
                return;
            Stopped = true;
            for (auto& [_, Thread] : Endpoints)
            {
                Close(*Thread);
                Thread->Retiring = true;
            }
        }
        Changed.notify_all();
        for (auto& [_, Thread] : Endpoints)
            if (Thread->Worker.joinable())
                Thread->Worker.join();
    }

    NativeModuleHost& Host;
    const ThreadIdentifier MainThreadId;
    std::mutex Mutex;
    std::condition_variable Changed;
    std::unordered_map<ThreadIdentifier, std::unique_ptr<Endpoint>> Endpoints;
    std::size_t Pending = 0;
    bool Stopped = false;
    bool DispatchingRoot = false; // 仅在入口主线程访问，用于禁止 threads.Pump 递归重入。
};

Value CreateThreads(const NativeModuleContext& Context)
{
    if (!Context.Host)
        return Value::Error("threads requires native host worker support");
    if (auto* Group = static_cast<ThreadGroup*>(Context.Host->GetWorkerState(ThreadsGuid)))
    {
        Context.Machine.ModuleState(ThreadsGuid) = Group;
        return {};
    }
    auto Group = std::make_shared<ThreadGroup>(*Context.Host);
    Context.Machine.ModuleState(ThreadsGuid) = Group.get();
    Context.Host->RegisterShutdown([Group] { Group->Finish(); }, [Group] { Group->Stop(); });
    return {};
}

constexpr NativeModuleDescriptor Descriptor{ThreadsGuid, "threads", CreateThreads};

} // namespace
} // namespace Feather

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    return &Feather::Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    using namespace Feather;
    using T = NativeValueType;
    auto Add = [&](const char* Name, Operation Op, NativeSignature Signature)
    {
        Registry.Function(Name, std::move(Signature),
                          [Op](NativeCallFrame& Frame)
                          {
                              auto* Group = std::any_cast<ThreadGroup*>(Frame.Machine().ModuleState(ThreadsGuid));
                              return Group->Invoke(Op, Frame);
                          });
    };
    Add("Start", Operation::Start, {T::Number, {{"function", T::Dynamic}, {"context", T::Dynamic}}});
    Add("Post", Operation::Post,
        {T::Bool, {{"target", T::Number}, {"function", T::Dynamic}, {"arguments", T::Dynamic, Value{}}}});
    Add("Current", Operation::Current, {T::Number, {}});
    Add("GetMainThread", Operation::GetMainThread, {T::Number, {}});
    Add("Pump", Operation::Pump, {T::Number, {{"limit", T::Number}}});
    Add("Join", Operation::Join, {T::Bool, {{"worker", T::Number}}});
}
