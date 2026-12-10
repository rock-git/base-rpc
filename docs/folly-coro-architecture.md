# folly::coro 架构图

源码:`third_party/folly/folly/experimental/coro`(folly commit `1b7cd103`,2023-06,命名空间 `folly::coro`)。
较新的 folly 已把它移到 `folly/coro`,类结构基本不变。base-rpc 用到的部分见第 8 节。

> 注:base-rpc 现已升级到 folly v2026.12.07.00(`third_party/folly/folly/coro`)。本文仍按旧版描述;最大的 API 差别是
> `task.scheduleOn(ex)` 被移除,改为 `co_withExecutor(ex, std::move(task))`,返回值同样是 `TaskWithExecutor`。

## 1. 分层总览

```mermaid
flowchart TB
  subgraph USER["用户代码"]
    U["Task&lt;T&gt; foo() { co_await ...; co_return v; }"]
  end

  subgraph ENTRY["入口 / 与同步世界的桥 (BlockingWait.h / Task.h / FutureUtil.h)"]
    BW["blockingWait(awaitable)<br/>BlockingWaitTask + BlockingWaitExecutor"]
    SO["task.scheduleOn(ex) → TaskWithExecutor<br/>.start() / .startInlineUnsafe() → SemiFuture"]
    SEMI["task.semi() → SemiFuture<br/>toTask(SemiFuture) / toSemiFuture"]
    SCOPE["AsyncScope / CancellableAsyncScope<br/>add() 后台任务, joinAsync() / cleanup()"]
  end

  subgraph COMB["组合器 (Collect / Merge / Concat / Transform / Filter / Timeout / Retry)"]
    COL["collectAll / collectAllTry / collectAllRange<br/>collectAny / collectAnyNoDiscard / collectAllWindowed"]
    TO["timeout / sleep / retryWithExponentialBackoff"]
    GENOPS["merge / concat / transform / filter (流式)"]
  end

  subgraph TYPES["协程类型 (Task.h / AsyncGenerator.h / Generator.h)"]
    TASK["Task&lt;T&gt; (惰性、未绑定 executor)"]
    TWE["TaskWithExecutor&lt;T&gt; (已绑定 executor)"]
    AG["AsyncGenerator&lt;Ref, Value&gt; (异步流)"]
    G["Generator&lt;T&gt; (同步生成器)"]
  end

  subgraph SYNC["协程同步原语"]
    BATON["Baton (一次性事件)"]
    MUTEX["Mutex / SharedMutexFair / SharedLock"]
    PF["Promise / Future / SharedPromise"]
    Q["UnboundedQueue / BoundedQueue<br/>SmallUnboundedQueue / AsyncPipe"]
  end

  subgraph CORE["核心机制 (await_transform 包装链)"]
    VIA["co_viaIfAsync (ViaIfAsync.h)<br/>恢复时回到父 executor"]
    CANCEL["co_withCancellation (WithCancellation.h)<br/>传播 CancellationToken"]
    STACK["co_withAsyncStack (WithAsyncStack.h)<br/>维护异步调用栈"]
    TRY["co_awaitTry / co_nothrow / co_error / co_result<br/>(ViaIfAsync.h / Result.h)"]
    CUR["co_current_executor / co_current_cancellation_token<br/>co_reschedule_on_current_executor / co_safe_point"]
  end

  subgraph BASE["基础设施"]
    EXT["ExtendedCoroutinePromise / ExtendedCoroutineHandle<br/>(Coroutine.h, 异常快速路径)"]
    TR["Traits.h: is_awaitable / awaiter_type_t / await_result_t"]
    DET["detail: InlineTask / BarrierTask / Barrier<br/>ManualLifetime / Malloc"]
    FOLLY["folly 基础: Executor::KeepAlive, CancellationToken,<br/>Try, exception_wrapper, RequestContext, AsyncStackFrame"]
  end

  U --> TASK
  BW --> TASK
  SO --> TWE
  SEMI --> TASK
  SCOPE --> TWE
  COL --> TASK
  TO --> TASK
  GENOPS --> AG
  TASK --> CORE
  TWE --> CORE
  AG --> CORE
  SYNC --> CORE
  CORE --> BASE
  COMB --> DET
  SCOPE --> DET
  BW --> DET
```

**分层说明**

| 层 | 职责 |
| --- | --- |
| 协程类型 | `Task` 是唯一的“普通异步函数”返回类型;`AsyncGenerator` 是异步流;`Generator` 只是同步迭代器,不涉及 executor。 |
| 核心机制 | `Task` / `AsyncGenerator` 的 promise 在 `await_transform` 里把每个 `co_await expr` 自动包成 `co_withAsyncStack(co_viaIfAsync(executor, co_withCancellation(token, expr)))`。用户不需要手动处理线程切换、取消传播和异步栈。 |
| 入口 | 协程是惰性的(`initial_suspend` = `suspend_always`),必须有人 `co_await` 或 `start()` 才会运行。`blockingWait` 在普通线程里同步等待;`scheduleOn().start()` / `semi()` 转成 Future;`AsyncScope` 负责启动“后台”任务并统一 join。 |
| 组合器 | 都基于 `detail::BarrierTask` + `detail::Barrier` 实现 fork/join;`collectAny*` 和 `timeout` 额外用 `CancellationSource` 取消落败的分支。 |
| 同步原语 | 挂起协程而不阻塞线程。`Baton` 是最底层的,`Promise/Future`、`timeout`、`sleep`、`Merge` 等都基于它。 |

## 2. 核心类关系(Task 体系)

```mermaid
classDiagram
  direction LR

  class Task~T~ {
    -coroutine_handle~TaskPromise~T~~ coro_
    +scheduleOn(KeepAlive) TaskWithExecutor~T~
    +semi() SemiFuture~T~
    friend co_viaIfAsync(KeepAlive, Task) Awaiter
    friend co_withCancellation(token, Task) Task
  }
  class Task_Awaiter["Task::Awaiter"] {
    -handle_t coro_
    +await_suspend(h) 对称转移到子协程
    +await_resume() T
    +await_resume_try() Try~T~
  }
  class TaskWithExecutor~T~ {
    -handle_t coro_
    +executor() Executor*
    +start() SemiFuture~T~
    +start(callback, token)
    +startInlineUnsafe()
    +operator co_await() Awaiter
  }
  class TWE_Awaiter["TaskWithExecutor::Awaiter"] {
    +await_suspend(h) executor.add(resume)
  }
  class TaskPromiseBase {
    -ExtendedCoroutineHandle continuation_
    -AsyncStackFrame asyncFrame_
    -Executor::KeepAlive executor_
    -CancellationToken cancelToken_
    +initial_suspend() suspend_always
    +final_suspend() FinalAwaiter
    +await_transform(awaitable)
    +operator new/delete (folly_coro_async_malloc)
  }
  class FinalAwaiter {
    +await_suspend() 返回 continuation 或 errorHandle
  }
  class TaskPromise~T~ {
    -Try~T~ result_
    +get_return_object() Task~T~
    +return_value(v)
    +yield_value(co_error / co_result)
    +getErrorHandle(ex)
  }
  class ExtendedCoroutinePromise {
    <<interface>>
    +getHandle()* coroutine_handle
    +getErrorHandle(ex)* pair
  }
  class ExtendedCoroutinePromiseImpl~P~
  class ExtendedCoroutineHandle {
    -coroutine_handle basic_
    -ExtendedCoroutinePromise* extended_
    +resume()
    +getErrorHandle(ex)
  }
  class AsyncStackFrame {
    <<folly/tracing>>
    parentFrame / returnAddress / stackRoot
  }
  class KeepAlive["Executor::KeepAlive"] {
    <<folly>>
  }
  class CancellationToken {
    <<folly>>
  }

  Task~T~ ..> TaskWithExecutor~T~ : scheduleOn()
  Task~T~ ..> Task_Awaiter : co_viaIfAsync()
  TaskWithExecutor~T~ ..> TWE_Awaiter : co_await
  Task~T~ o-- TaskPromise~T~ : coroutine_handle
  TaskWithExecutor~T~ o-- TaskPromise~T~ : coroutine_handle
  TaskPromiseBase <|-- TaskPromise~T~
  ExtendedCoroutinePromise <|-- ExtendedCoroutinePromiseImpl~P~
  ExtendedCoroutinePromiseImpl~P~ <|-- TaskPromise~T~
  TaskPromiseBase *-- FinalAwaiter
  TaskPromiseBase *-- ExtendedCoroutineHandle : continuation_
  TaskPromiseBase *-- AsyncStackFrame
  TaskPromiseBase *-- KeepAlive
  TaskPromiseBase *-- CancellationToken
  ExtendedCoroutineHandle --> ExtendedCoroutinePromise
```

**要点**

- **`Task<T>`**:只持有一个 `coroutine_handle<TaskPromise<T>>`,只能移动,析构时销毁未启动的帧。它**没有** `operator co_await`,所以只能在另一个 `Task`/`AsyncGenerator` 里 `co_await`(要先经过 promise 的 `await_transform` → `co_viaIfAsync`,在这里把父协程的 executor 注入子协程),或者先 `scheduleOn(ex)`。这就是 “Task 是 SemiAwaitable” 的含义。
- **`TaskWithExecutor<T>`**:已经绑定了 executor,是真正的 Awaitable,可以在任何地方 `co_await`,也可以 `start()` 成 `SemiFuture`。它的 `Awaiter` 在 `await_suspend` 里调用 `executor->add(...)`,所以一定会切到目标 executor 上执行。
- **`TaskPromiseBase`**:保存运行上下文 —— continuation(谁在等我)、executor、取消 token、异步栈帧。`operator new/delete` 走 `folly_coro_async_malloc`(detail/Malloc.h)。
- **`TaskPromise<T>`**:用 `Try<T>` 保存结果或异常;`co_yield co_error(ex)` / `co_yield co_result(try)` 可以不抛异常直接带着错误结束。`TaskPromise<void>` 是特化版本。
- **`ExtendedCoroutinePromise` / `ExtendedCoroutineHandle`**:`continuation_` 不是普通的 `coroutine_handle<>`,而是带虚接口的扩展句柄。子任务以异常结束时,`FinalAwaiter` 调用 `continuation_.getErrorHandle(ex)`;如果父协程正处于 `co_await co_nothrow(...)`(`BypassExceptionThrowing::ACTIVE`),父协程会直接被 `co_error` 结束,异常一路向上传递而不经过 throw/catch。

## 3. `co_await` 包装链(ViaIfAsync / WithCancellation / WithAsyncStack)

`TaskPromiseBase::await_transform(expr)` 等价于:

```cpp
co_withAsyncStack(co_viaIfAsync(executor_, co_withCancellation(cancelToken_, expr)))
```

```mermaid
flowchart LR
  E["expr<br/>(Task / SemiFuture / Baton / 任意 Awaitable)"]
  C["co_withCancellation(token, expr)<br/>Task: 设置子 promise 的 token<br/>其他: 有 tag_invoke 重载才处理,否则原样返回"]
  V["co_viaIfAsync(executor, …)"]
  V1["类型有 viaIfAsync() 方法 / 自定义重载<br/>例: Task → Task::Awaiter(继承 executor,对称转移)<br/>SemiFuture → 在 executor 上 via"]
  V2["普通 Awaitable → ViaIfAsyncAwaitable<br/>→ ViaIfAsyncAwaiter + detail::ViaCoroutine"]
  S["co_withAsyncStack(…)<br/>ViaIfAsyncAwaitable → StackAwareViaIfAsyncAwaitable<br/>已感知异步栈的类型原样返回"]
  R["实际 Awaiter"]
  E --> C --> V
  V --> V1 --> S
  V --> V2 --> S
  S --> R
```

```mermaid
classDiagram
  direction LR
  class ViaIfAsyncAwaitable~A~ {
    -KeepAlive executor_
    -A awaitable_
    +operator co_await() ViaIfAsyncAwaiter
  }
  class StackAwareViaIfAsyncAwaitable~A~ {
    +operator co_await()
  }
  class ViaIfAsyncAwaiter~StackAware, A~ {
    -ViaCoroutine viaCoroutine_
    -Awaiter awaiter_
    +await_suspend(h) 以 viaCoroutine 作为 continuation 交给内层
  }
  class StackAwareViaIfAsyncAwaiter~A~
  class ViaCoroutine~IsStackAware~ {
    -coroutine_handle~promise_type~ coro_
    +create(executor)
    +setContinuation(h)
  }
  class ViaCoroutinePromiseBase {
    -KeepAlive executor_
    -ExtendedCoroutineHandle continuation_
    -AsyncStackFrame* asyncFrame_
    -RequestContext context_
    #scheduleContinuation() executor.add(resume continuation)
  }
  ViaIfAsyncAwaitable~A~ ..> ViaIfAsyncAwaiter~StackAware, A~
  ViaIfAsyncAwaitable~A~ ..> StackAwareViaIfAsyncAwaitable~A~ : co_withAsyncStack
  StackAwareViaIfAsyncAwaitable~A~ ..> StackAwareViaIfAsyncAwaiter~A~
  StackAwareViaIfAsyncAwaitable~A~ ..> ViaIfAsyncAwaiter~StackAware, A~ : 内层不感知异步栈
  ViaIfAsyncAwaiter~StackAware, A~ *-- ViaCoroutine~IsStackAware~
  StackAwareViaIfAsyncAwaiter~A~ *-- ViaCoroutine~IsStackAware~
  ViaCoroutinePromiseBase <|-- ViaCoroutine_promise_type
  ViaCoroutine~IsStackAware~ o-- ViaCoroutine_promise_type
```

**原理**:`ViaCoroutine` 是一个“假 continuation”协程。内层 awaitable 完成时恢复的是它,它在 `final_suspend` 中保存 `RequestContext`,然后 `executor->add()` 把真正的父协程调度回父 executor。所以无论 I/O 回调在哪个线程完成,`co_await` 之后的代码总是在父协程的 executor 上运行。名字里的 “IfAsync” 指:如果 `await_ready()` 为 true(同步完成),就不切换线程。

其他相关 CPO:

| 名称 | 文件 | 作用 |
| --- | --- | --- |
| `co_awaitTry(x)` | ViaIfAsync.h | 包成 `TryAwaitable`,结果为 `Try<T>`,异常不抛出 |
| `co_nothrow(x)` | ViaIfAsync.h | `NothrowAwaitable`,异常直接让当前协程以错误结束(不经过 throw) |
| `co_error` / `co_result` / `co_cancelled` | Result.h | `co_yield` 用来直接结束协程并带出错误/Try |
| `co_current_executor` / `co_current_cancellation_token` | CurrentExecutor.h | 由 `await_transform` 特殊处理,立即返回 promise 里的值 |
| `co_reschedule_on_current_executor` | CurrentExecutor.h | 主动让出,重新排队到当前 executor |
| `co_safe_point` | Task.h | 已请求取消时直接以 `OperationCancelled` 结束 |
| `co_invoke(f, args...)` | Invoke.h | 把 lambda 的捕获移进协程帧,避免捕获悬空 |
| `co_scope_exit` | ScopeExit.h | 协程退出时运行的异步清理(`ScopeExitTask`) |
| `co_withExecutor` / `co_detachOnCancel` / `timed_wait` | 各自同名头文件 | 辅助工具 |

## 4. 关键时序

### 4.1 在 Task 中 `co_await` 子 Task(同一 executor,对称转移)

```mermaid
sequenceDiagram
  participant P as 父 Task (TaskPromise)
  participant AT as await_transform
  participant A as Task::Awaiter
  participant C as 子 Task (TaskPromise)
  P->>AT: co_await child()
  AT->>C: co_withCancellation: setCancelToken(父 token)
  AT->>A: co_viaIfAsync: setExecutor(父 executor),返回 Awaiter
  P->>A: await_suspend(父 handle)
  A->>C: continuation_ = 父, push 异步栈帧
  A-->>C: return coro_ (对称转移,不经 executor)
  C->>C: 执行到 co_return v → result_ = v
  C->>P: FinalAwaiter: pop 栈帧, 返回 continuation_ (对称转移)
  P->>A: await_resume() → 取出 result_,销毁子协程帧
```

子 Task 和父 Task 使用同一个 executor,所以不需要切换线程。子协程内部的 `co_await` 再经过 `ViaIfAsync` 回到这个 executor。

### 4.2 从同步代码启动

```mermaid
sequenceDiagram
  participant M as main / 普通线程
  participant BW as blockingWait
  participant BT as BlockingWaitTask
  participant EX as BlockingWaitExecutor (DrivableExecutor)
  participant T as Task
  M->>BW: blockingWait(task)
  BW->>EX: 栈上创建 executor
  BW->>BT: makeRefBlockingWaitTask(co_viaIfAsync(EX, task))
  BT->>T: 启动, T 中的续体都投递到 EX
  loop 直到 BT 完成
    BW->>EX: drive() 在当前线程执行队列
  end
  BT-->>M: 返回结果 / 重新抛异常
```

- `blockingWait(awaitable)`:参数已经是 Awaitable(如 `TaskWithExecutor`)时,不带 executor,通过 `folly::fibers::Baton` 阻塞等待。
- `blockingWait(semiAwaitable)`:参数是 `Task` 时,会创建一个 `BlockingWaitExecutor`,在当前线程驱动它。
- `scheduleOn(ex).start()`:内部用 `detail::InlineTaskDetached` 包一层,`co_awaitTry` 拿到结果后写入 `folly::Promise`。
- **不要**在 executor 线程里调用 `blockingWait`,可能死锁。

## 5. 并发组合:collectAll / collectAny / AsyncScope

```mermaid
classDiagram
  direction LR
  class collectAll["collectAll / collectAllTry / collectAllRange"] {
    <<function, 返回 Task>>
  }
  class collectAny["collectAny / collectAnyNoDiscard"] {
    <<function, 返回 Task>>
  }
  class AsyncScope {
    -detail::Barrier barrier_
    -exception_wrapper maybeException_
    +add(TaskWithExecutor / Awaitable)
    +joinAsync() Task~void~
    +cleanup() SemiFuture
    +remaining()
  }
  class CancellableAsyncScope {
    -CancellationSource cancellationSource_
    -AsyncScope scope_
    +add() 自动 co_withCancellation
    +cancelAndJoinAsync()
  }
  class BarrierTask {
    <<detail>>
    +start(Barrier*)
    final_suspend → barrier.arrive()
  }
  class DetachedBarrierTask {
    <<detail>>
    分离运行, 完成时 arrive
  }
  class Barrier {
    <<detail>>
    -atomic count
    +add(n) / arrive() / arriveAndWait()
  }
  class CancellationSource {
    <<folly>>
  }
  collectAll ..> BarrierTask : 每个输入一个
  collectAll ..> Barrier : N+1 计数
  collectAll ..> CancellationSource : 任一失败时取消其余
  collectAny ..> collectAll : 基于它实现
  collectAny ..> CancellationSource : 第一个完成后取消其余
  AsyncScope *-- Barrier
  AsyncScope ..> DetachedBarrierTask : add() 时创建
  CancellableAsyncScope *-- AsyncScope
  CancellableAsyncScope *-- CancellationSource
  BarrierTask --> Barrier
  DetachedBarrierTask --> Barrier
```

- **collectAll**:为每个 SemiAwaitable 生成一个 `BarrierTask`(内部 `co_viaIfAsync` 到父 executor),共享一个 `Barrier`。父协程 `arriveAndWait()`,最后一个到达的任务恢复父协程。某个子任务抛异常时,通过 `CancellationSource` 请求取消其余任务。
- **collectAllTry**:不取消,每个结果都包成 `Try`。
- **collectAllWindowed / collectAllRange**:按范围或并发窗口执行。
- **collectAny**:第一个完成后取消其余,并**等待它们全部退出**(结构化并发)。
- **AsyncScope**:`add()` 不等待任务完成(fire-and-forget),但析构前必须 `joinAsync()` 或 `cleanup()`,否则 CHECK 失败。加入的任务必须先 `scheduleOn`,并且不应抛异常(默认 `DFATAL`;用 `AsyncScope(true)` 时会在 join 时重新抛出)。

## 6. 异步流与同步原语

```mermaid
classDiagram
  direction LR
  class AsyncGenerator~Ref, Value~ {
    -coroutine_handle coro_
    +next() NextSemiAwaitable
  }
  class AsyncGeneratorPromise {
    -ExtendedCoroutineHandle continuation_
    -AsyncStackFrame asyncFrame_
    -KeepAlive executor_
    -CancellationToken cancelToken_
    -ManualLifetime~Ref~ value_
    +yield_value(v) YieldAwaiter
    +await_transform() 同 Task 的包装链
  }
  class NextResult {
    +has_value() / value()
  }
  class Generator~T~ {
    同步, begin()/end() 迭代
  }
  class StreamOps["merge / concat / transform / filter / accumulate"]
  class AsyncPipe~T~ {
    create() → (AsyncGenerator, AsyncPipe)
    +write(v) / close()
  }
  class Baton {
    +operator co_await() WaitOperation
    +post() / reset() / ready()
  }
  class Mutex {
    +co_lock() / co_scoped_lock()
    +try_lock() / unlock()
  }
  class SharedMutexFair {
    +co_lock() / co_lock_shared() / co_scoped_lock_shared()
  }
  class SharedLock~M~
  class Promise_Future["coro::Promise~T~ / coro::Future~T~"] {
    PromiseState: Try~T~ + Baton
  }
  class SharedPromise~T~
  class Queues["UnboundedQueue / BoundedQueue"] {
    fibers::Semaphore 计数
  }
  class SmallUnboundedQueue

  AsyncGenerator~Ref, Value~ o-- AsyncGeneratorPromise
  AsyncGenerator~Ref, Value~ ..> NextResult : co_await next()
  StreamOps ..> AsyncGenerator~Ref, Value~ : 输入/输出
  AsyncPipe~T~ ..> AsyncGenerator~Ref, Value~ : 读端
  AsyncPipe~T~ --> SmallUnboundedQueue
  SmallUnboundedQueue --> Baton
  SmallUnboundedQueue --> Mutex
  Promise_Future --> Baton
  SharedPromise~T~ --> Promise_Future
  SharedMutexFair ..> SharedLock~M~
```

- **AsyncGenerator**:promise 结构和 `TaskPromiseBase` 基本相同(executor / token / 异步栈 / 同样的 `await_transform`),区别是用 `co_yield` 多次产出值。消费方 `while (auto item = co_await gen.next())`。`AsyncPipe` 把“回调推数据”变成一个 `AsyncGenerator`。
- **Baton**:用一个原子变量保存状态(未触发 / 已触发 / 等待者链表头)。`post()` 恢复所有等待者。`timeout`、`sleep`、`coro::Promise`、`detachOnCancel` 都基于它。
- **Mutex / SharedMutexFair**:等待者挂在侵入式链表上,`unlock()` 时把锁交给下一个等待者。恢复点经过 `ViaIfAsync`,所以等待者会回到自己的 executor。
- 这些原语都**不阻塞线程**,只挂起协程。

## 7. 文件索引

| 类别 | 文件 |
| --- | --- |
| 基础 | `Coroutine.h`(标准协程头适配、`ExtendedCoroutine*`、`ready_awaitable`、`variant_awaitable`),`Traits.h`,`detail/{Traits,Helpers,Malloc,ManualLifetime}.h` |
| 协程类型 | `Task.h`,`AsyncGenerator.h`,`Generator.h`,`detail/InlineTask.h`,`detail/BarrierTask.h`,`ScopeExit.h`,`AutoCleanup*`(新版) |
| 上下文传播 | `ViaIfAsync.h`,`WithCancellation.h`,`WithAsyncStack.h`,`AsyncStack.h`,`CurrentExecutor.h`,`detail/CurrentAsyncFrame.h`,`Result.h`,`Invoke.h` |
| 启动/桥接 | `BlockingWait.h`,`FutureUtil.h`,`AsyncScope.h`,`RustAdaptors.h`,`GtestHelpers.h`(`CO_TEST`),`GmockHelpers.h` |
| 组合器 | `Collect*.h`,`Merge*.h`,`Concat*.h`,`Transform*.h`,`Filter*.h`,`Accumulate*.h`,`Timeout*.h`,`Sleep*.h`,`Retry.h`,`DetachOnCancel.h`,`TimedWait.h` |
| 同步原语 | `Baton.h`,`Mutex.h`,`SharedMutex.h`,`SharedLock.h`,`Promise.h`,`SharedPromise.h`,`detail/Barrier.h` |
| 队列/管道 | `UnboundedQueue.h`,`BoundedQueue.h`,`SmallUnboundedQueue.h`,`AsyncPipe.h` |
| 调试 | `scripts/gdb.py`(打印异步栈),`folly/tracing/AsyncStack.h`(`AsyncStackFrame` / `AsyncStackRoot`) |

## 8. base-rpc 中的使用

`src/` 中用到的 `folly::coro` 组件:

| 组件 | 位置 / 用途 |
| --- | --- |
| `Task` | `common/utils/Coroutine.h`:`CoTask<T>` / `CoTryTask<T>` 是它的别名,所有异步 RPC 接口(`ClientContext::call` 等)都返回它 |
| `co_awaitTry`,`co_current_executor`,`Invoke.h` | 接口内部的错误处理、取 executor(`TcpSocket.cc`)、Listener / Server |
| `blockingWait` | `Listener.cc`(建 socket)、`DynamicCoroutinesPool.cc`、`ClientMockContext`;`ClientContext::callSync` **不走协程**,直接用 `sync::ConnectionPool` |
| `Baton` | `Waiter.h`(等待 RPC 响应)、`Transport.h`(读写收尾)、`IBSocket.h`、协程池 |
| `sleep`,`timeout`,`collectAnyNoDiscard`,`collectAllRange` | 后台循环与退避(`IOWorker`/`Listener`/`ThreadPoolGroup`…)、`RDMABuf.cc` 超时、`CoroutinesPool.h`、`IBSocket.cc` 批量 |
| `Mutex`,`SharedMutex`,`Promise` | `ib/RDMABuf`、`ib/IBConnect`、`ib/IBSocket` |
| `folly::coro::Transport` / `ServerSocket`(`folly/io/coro`) | `Listener`、`TcpSocket` 的协程 socket |
