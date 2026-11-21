# Single-Threaded epoll Reactor and Nested Event Pump

Status: accepted (nested pump scope refined by [ADR-0012](./0012-reactor-native-async-core-and-scoped-nested-pump.md))

Pike multiplexes all network transfers (`CURLM`), child processes (`pipe2` + `pidfd`/`signalfd`), timers (`timerfd`), and terminal input onto a single-threaded Linux `epoll` reactor instead of `Boost.Asio` thread pools or coroutines. When synchronous guest code inside the Codemode JS sandbox invokes an asynchronous host tool, the host bridge drives a bounded nested event pump (`EventLoop::RunUntil`) on the same thread until that tool resolves or times out, preserving 100% deterministic, lock-free execution across the entire process.
