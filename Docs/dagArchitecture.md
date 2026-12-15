# Typed DAG architecture and A77 acceptance boundary

## Implemented scope

The graph module provides typed topology construction and executable graphs:

| Component | Responsibility |
| --- | --- |
| `GraphBuilder` | Typed nodes, input/control dependencies, computations, conditions and finalizers |
| `GraphDefinition<T>` | Shared immutable topology and computation plan |
| `GraphExecutionContext` | Read-only packet access and cooperative stop query during an invocation |
| `NodeOutcome<T>` | Terminal state, status and optional typed value for finalizers |
| `GraphExecutor<T>` | Bounded admission, node scheduling, per-image state and ordered delivery |
| `VisionRuntime` | Explicit `createGraphExecutor` and `createGraphStreamSession` C++ entry points |

Headers are in [graph](../Runtime/include/graph); non-template validation is in
[graphBuilder.cpp](../Runtime/src/graph/graphBuilder.cpp).
The `<graph>` and `<visionruntime>` aggregate headers expose the module.

Existing serial, stage-parallel, task-parallel and batch paths are unchanged.
Profiles do not dynamically construct graphs. No A77 source/submodule is
modified, and no real A77 or multi-model product path is enabled automatically.
Generic executor tests and the A77 topology fixture do not certify detection
accuracy, production integration or speedup.

## Construction and computation contracts

- `addNode<Output, Inputs...>(name)` declares one output; use a struct for
  multiple fields. Nodes with no inputs are roots.
- `bind(node, ports...)` checks input types/count at compile time. Non-root
  inputs must be bound exactly once.
- `after(predecessor, successor)` adds a control dependency without data.
- `compute(node, function)` requires a const-invocable callable accepting
  `const GraphExecutionContext&` and `const Inputs&...`, returning
  `Result<Output>`.
- `when(node, predicate)` accepts the same successful input types and returns
  bool. False produces `Skipped`, not an empty success.
- `finalize(node, function)` accepts `NodeOutcome<Inputs>...` instead of input
  references, so it can inspect failed/skipped predecessors. It cannot be
  combined with `when` or a second computation.
- `std::move(builder).build(output)` consumes the builder on success or failure.
  Handles must belong to it; names must be nonblank and unique, all inputs must
  be bound, combined data/control edges must be acyclic, and every node must
  contribute to the output.
- Repeated input ports retain order/multiplicity; scheduling edges are
  deduplicated. Stable topology order is not a promise of completion order.
- Topology-only definitions are valid for inspection, but executor creation
  rejects any definition missing a node computation.

Callables are stored in the shared definition, not cloned per worker.
Const invocation does not guarantee thread safety: shared captures, algorithm
instances and vendor handles must support concurrent calls or be synchronized
by the application. No automatic backend binding or instance replication occurs.

## Execution and ownership

```text
GraphBuilder --build--> GraphDefinition + bound computations
                                 |
                      GraphExecutor.submit(packet)
                                 |
                   per-image Run / NodeRun state
                                 |
                 fixed workers select Ready nodes
                                 |
               execute outside the scheduler mutex
                                 |
            publish results / advance dependencies under mutex
                                 |
                 FIFO delivery thread: observer,
                 future, callback, release admission slot
```

The executor uses mutex-protected per-image state and condition variables.
There is no separate coordinator thread, ready queue or completion-event queue.
Workers scan ready nodes with round-robin selection across admitted images;
they never wait for child work on the same pool. No OpenCV global thread
settings are changed and no outer task-parallel executor is required.

`workerCount` and `maxInFlight` must be positive (defaults: 1 and 16).
`maxInFlight` includes queued/running graphs, out-of-order results and the
currently executing delivery callback. It is a graph-count limit, not a byte
budget or a bound on caller-retained results. A full executor either returns
`QueueFull` or blocks an external submitter according to `queueFullPolicy`
(default: Drop). An internal worker/callback cannot block on its own capacity.

Each run owns a move-only `PipelinePacket`. Computations receive const access;
published intermediate values are shared read-only and released after the last
dependent node terminates. Outputs that retain image leases extend those
lifetimes explicitly. The packet is finished before result completion.
`GraphExecutionContext`, its stop query and `NodeOutcome` views are invocation-
scoped and must not escape. The final result must be copyable for shared futures.

## Failure, stop and observation

Nodes distinguish Pending, Ready, Running, Succeeded, Failed, Skipped and
Cancelled. A normal node runs only after every data/control predecessor
succeeds; otherwise it is skipped. A finalizer can run after failed/skipped
predecessors and implements explicit business error priority. Independent
branches may continue; completion order must not decide business evidence.

Cancellation and deadlines suppress unstarted work, including finalizers;
running computations finish safely. `stopRequested()` lets computations poll.
The optional task timeout accepts 1..86400000 milliseconds and covers admission
waiting through delivery, using capture time when available. It cannot preempt
a running vendor call or guarantee callback delivery at the deadline.

Graceful stop rejects new work and drains accepted tasks. Immediate stop requests
cancellation for accepted tasks. All accepted images complete once in submission
order; a slow earlier image or callback applies backpressure. Only external
control threads may call `wait()`. A permanently blocked callable still prevents
shutdown. Node and observer exceptions are reported rather than killing workers.

The timing observer runs on the delivery thread, before future/callback
completion, with node entries in declaration order. It reports state, status,
ready-to-run waiting and execution time. It does not expose a dedicated graph
wall-clock or speculation metric; node-time sums are not end-to-end latency.

## A77 topology fixture and pending integration

The [fixture](../Runtime/tests/graph/a77HeadGraphContractTest.cpp) uses local
placeholder types, not A77 algorithms. It preserves the intended dependencies:

```mermaid
flowchart TD
    gray[gray_input] --> localization --> terminals
    terminals --> rim[B.rim_paths] --> attachment[B.attachment_graph]
    terminals --> features[C.features]
    features --> c1[C.sidewall_filament]
    features --> raw2[C.terminal_raw]
    terminals --> raw3[C.junction_raw]
    c1 --> commit2[C.terminal_commit]
    raw2 --> commit2
    commit2 --> commit3[C.junction_commit]
    raw3 --> commit3
    attachment --> merge[branch_merge]
    commit3 --> merge
    merge --> decision
```

B/C branches need not serialize. Terminal raw waits for C.features, not C1;
junction raw need not wait for C.features. Canonical commits preserve C1 -> C2
-> C3; junction evidence enters only through its commit. The real merge must
observe both branch terminals, adopt B first, conditionally adopt C, and retain
canonical failure priority, partial evidence and completeness. The fixture
checks topology only; it does not bind these finalizer or condition semantics.

Real A77 integration remains opt-in and requires:

- Freeze the source, executable and 73-image input hashes for a new baseline.
- Compare one-worker and multi-worker results with the frozen serial/reference
  path: decisions, reasons, completeness, candidate order/ownership/boxes and
  evidence must match, excluding timing fields.
- Inject shared-prefix/B/C/speculative failures and test stride/offset, read-only
  input, isolated workspaces, overload, slow callbacks and stop/cancel behavior.
- Preserve public semantic timing order and map raw/commit internals correctly.
- Measure throughput, wall-clock P50/P95/P99, waiting and memory against serial
  and ExactParallelBC on the same host/configuration. The existing 32 ms goal
  is not proof of DAG acceptance; agree thresholds before replacing production.

## Targeted validation

Use an existing configured build with tests enabled:

```powershell
cmake --build Build\OpenCvCpuValidation --target graphBuilderTest graphExecutorTest --parallel 4
ctest --test-dir Build\OpenCvCpuValidation -R '^(GraphBuilderTest|GraphExecutorTest|A77HeadGraphContractTest)\.' --output-on-failure --timeout 60
```

These tests cover topology, typed computation, branch concurrency, bounded/FIFO
delivery, finalizers, conditions, cancellation, deadlines, ownership and observer
isolation. They do not run the A77 application, real models or performance gates.
