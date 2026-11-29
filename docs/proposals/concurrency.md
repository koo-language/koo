# Proposal: tasks, cancellation and fan-out (SPEC 0.5, Section 7)

Status: for review. It replaces `docs/book/concurrency-proposal.md`, which it answers
point by point in Section 11. The unwinding it depends on has been tried on every target
Koo builds for, with the personality function it will ship and on a stack like a task's.
The sources are in `unwind-spike/` (4.3, step 10).

## 1. Goal

A handler calls three upstreams at once. It either collects every reply or takes the
first success. The work still outstanding is cancelled when the request's deadline
passes or its client disconnects.

```koo
import std/http

type Quote = { price: string, stock: string, eta: string, review: string, recs: string }

fn quote(req: http.Request) -> http.Response ! http.Error {
    id := req.param("id")
    // All three at once, in the time of the slowest.
    (price, stock, eta) := all(http.get("http://pricing/{id}"), http.get("http://stock/{id}"), http.get("http://shipping/{id}"))?
    // The first replica that answers. One that refuses the connection at once does not win.
    review := race(http.get("http://reviews-a/{id}"), http.get("http://reviews-b/{id}"))?
    // At most 200 ms for the recommendations; after that the page goes without them.
    recs := match with_timeout(200ms, () -> http.get("http://recs/{id}")) {
        reply => reply.body
        ! late: Timeout => "[]"
        ! e: http.Error => fail e
    }
    return http.json(Quote { price: price.body, stock: stock.body, eta: eta.body, review: review.body, recs })
}

fn main() ! http.Error {
    var app := http.App.new()
    app.get("/quote/:id", quote)
    app.serve(port: 8080)?
}
```

When the request's deadline passes or its client goes away, every call still waiting in
this handler is cancelled, its connection is closed, and the handler unwinds. The server
answers 503, or logs 499 for a client that has gone. Nothing the handler held stays
allocated.

Today `koo check` accepts this program except for the three "not supported yet" errors
on `all`, `race` and `with_timeout`. It is Phase 2's acceptance test (Section 5), run
against three local upstreams with set delays.

Its semantics are already in SPEC Sections 5.7, 5.9, 7.1, 7.2, 7.6, 7.7 and 10.3. This
proposal builds that part of the language. It changes the specification only as Section
3 says, and says why.

## 2. What is built, and what is not

**Built by this proposal:**
- **Constructs:** `scope` and `spawn` (in a scope), `all`, `race`, `xs.map_parallel(f)`,
  `xs.map_parallel_settled(f)`, `with_timeout`, `isolate`, `Timeout` and `Panic`.
- **Task API:** `std/task` with `task.context()`.
- **Cancellation (§7.7):** it unwinds, cannot be observed or suppressed, stops at
  `with_timeout` and `scope` as the spec says, and frees what the unwound frames held.
- **The request:** the deadline and the client's disconnect cancel the request's task,
  as §10.3 says. Today the handler is sent an error instead.
- **Clients:** the HTTP client, `std/sql` and `std/net` answer cancellation and never
  put back into a pool a connection that is part way through an exchange.
- **Actors:** asks from tasks, with §7.3's ask chain carried in the context and across
  processes.

**Not built.** The spec is unchanged for these, and each stays on the README's "Not yet"
list:
- `Channel` and `select`; `spawn` directly in an actor method.
- Running one thread's tasks on several threads at once, and §7.1's 10 ms fairness among
  tasks that share a thread (4.2 says why, and why nothing here precludes it).
- `task.yield()` and `task.blocking()`.
- `runtime.*` keys in `koo.toml`; there is no `koo.toml` yet.
- `defer` and resources.
- Panics that unwind: they still jump, as today (4.3, step 8).
- Streamed request and response bodies, and a TCP listener: separate proposals, not
  needed for the goal.

## 3. Changes to the specification

**What they change.**
- **S1** says how tasks are built on native targets, and what of §7.1's design that
  leaves unbuilt, in §7.1, §9.5, §11.1, §12.2, §12.5, §13.1, §13.5, §13.6 and §14.
- **S2** replaces §7.3's rule for detecting a cycle with one that catches every cycle.
- **S3** says when an asker whose method runs in its own task stops waiting, which is
  observable under §7.7.
- **S4 and S5** add a bound each. Exceeding one panics, as §7.1's depth limits do; S5 is
  a compile error when the limit is a constant.
- **S6** updates §15.1 and §13.7, which describe what is built.

**S1. Tasks on stacks on native targets.** This settles open question 10 of §14. Its
alternative, "fixed-size virtual-memory stacks natively with a transform on Wasm", is
the one taken.
- The compiler has no suspension lowering, and the server's handlers already run on
  stacks of their own (`fiber.rs`).
- §13.5 lets a mechanism change while Sections 5 and 7 hold. Where Sections 7 and 11
  themselves describe the mechanism, S1 amends them, and says what is not built.

The replacements, in the order of the spec:

- **§7.1, first paragraph.** "Starting one costs one small allocation, and a service may
  run millions. The runtime multiplexes tasks over worker threads, one per core by
  default." becomes:

  > Starting one costs little more than an allocation, and a process may run thousands
  > (Section 13.5 gives the bound). The runtime multiplexes tasks over its threads;
  > Section 13.5 says on which. On native targets today, a task runs on the thread that
  > started it.

- **§7.1, second paragraph.** "The compiler works out which functions can suspend and
  compiles them accordingly (Section 13.5); the programmer never sees the distinction,
  and it is identical on native targets and WebAssembly." becomes:

  > On WebAssembly the compiler works out which functions can suspend and compiles them
  > accordingly; on native targets each task has a stack of its own, and nothing is
  > compiled differently (Section 13.5). The programmer never sees the distinction, and
  > a program behaves the same on both.

- **§7.1 "Fairness".** After the bold title add:

  > Not built for tasks that share a thread (Section 13.5): there, a task that computes
  > holds back the other tasks of its thread until it suspends. What follows is the
  > design, and holds for actors' threads today.

- **§7.1 "Depth".** The whole paragraph becomes:

  > A task's call depth is bounded. On native targets each task has a stack of its own of
  > 8 MiB with an unmapped guard region below it, and running into the region panics
  > (Section 5.9; Section 15.1 records the one case in which the reference
  > implementation ends the process instead). On WebAssembly the
  > frames of functions that suspend count against a memory limit, 1 GB by default
  > (`runtime.max_task_memory`), and exceeding it panics. Other functions run on the
  > engine's call stack, whose exhaustion traps, as Section 9.5 states. The number of
  > live tasks in a process is bounded too (Section 13.5).

- **§9.5.** "This is the same suspension lowering as on native targets (Section 13.5),
  not an emulation." becomes "This is the suspension lowering of Section 13.5, not an
  emulation."
- **§11.1.** "Tasks move between worker threads at suspension points; a C library with
  thread affinity must be driven" becomes:

  > Tasks may move between worker threads at suspension points (on native targets today
  > they do not, Section 13.5); a C library with thread affinity must be driven

  The rest of the sentence stays.
- **§12.2.** "two inferred summaries per function, *may suspend* and *may keep* a
  borrowed argument, which keep suspension lowering and ownership optimization local to
  each package" becomes "two inferred summaries per function, *may suspend* (*may
  unwind* on native targets, Section 13.5) and *may keep* a borrowed argument, which keep
  suspension lowering and ownership optimization local to each package".
- **§12.5.** The sentence "Because a suspended task is a chain of frames on the heap
  rather than a thread stack (Section 13.5), the compiler emits the frame layouts and
  ships debugger extensions that print a task's logical call stack; a panic report and
  `koo build --traces` print the same logical stack." becomes:

  > On native targets a suspended task's frames are on its own stack, which a debugger
  > shows as it shows a thread's. On WebAssembly a suspended task is a chain of frames on
  > the heap (Section 13.5), so the compiler emits the frame layouts and ships debugger
  > extensions that print a task's logical call stack. On both, a panic report and `koo
  > build --traces` print the logical stack.

- **§13.1, pipeline step 8.** "8. **Suspension lowering**: the instantiated, inlined
  functions that may still suspend become state machines (Section 13.5)." becomes "8.
  **Suspension lowering**: on WebAssembly, the instantiated, inlined functions that may
  still suspend become state machines (Section 13.5)."
- **§13.5, the bullet "Tasks are stackless."** The whole bullet, from "**Tasks are
  stackless.**" to "allocates its frame separately.", becomes:

  > **Tasks.** On native targets each task runs on a stack of its own: 8 MiB of address
  > space, of which only the pages it touches are memory, with an unmapped guard region
  > of 64 KiB below it. Running into the region is caught and panics. Stacks are kept and reused. On
  > WebAssembly, which has no stack switching, tasks are stackless. Pipeline step 8 turns
  > every function that may suspend into a state machine whose frame holds exactly the
  > locals that are live across a suspension, and a task is a chain of such frames. A
  > function that cannot suspend, which is most code, is an ordinary function on the
  > worker thread's stack. Frames along a statically known call chain are laid out in
  > one allocation; a recursive call or an indirect call (through an interface value or a
  > function value) to a function that may suspend allocates its frame separately.

- **§13.5 "Suspension is inferred."** "**Suspension is inferred.**" becomes
  "**Suspension is inferred** on WebAssembly." The rest of the bullet stays.
- **§13.5, the bullet "No pointer into a thread stack survives a suspension."** The
  whole bullet becomes:

  > **On WebAssembly, no pointer into a thread stack survives a suspension.** Nothing is
  > relocated and no stack maps are required of the emitter. On native targets a task's
  > stack is never moved, so pointers into it stay valid.

- **§13.5 "Scheduler".** The whole bullet becomes:

  > **Scheduler:** every thread that runs tasks has a scheduler of its own, and a task
  > runs on the thread that started it. Spreading tasks over threads by work stealing is
  > the plan and is not built. A single worker on WebAssembly.

- **§13.5 "Actors".** "An ask is a message carrying a one-shot reply slot and the
  asker's ask chain (Section 7.3)." becomes "An ask is a message carrying a one-shot
  reply slot and the asker's ask chain (Section 7.3); in a program of one process the
  reference implementation runs the method in the asker's own task instead (Section
  15.1)."
- **§13.5 "Fairness without preemption".** After its bold title add: "Not built for
  tasks that share a thread: on native targets the reference implementation runs a
  thread's tasks one at a time, and a computing task holds back the others of its thread
  until it suspends."
- **§13.5 "Unwinding".** "Panics and cancellation unwind through landing pads at call
  sites" becomes:

  > Cancellation unwinds through landing pads at call sites (panics, in the reference
  > implementation, still jump to the nearest guard and skip them, Section 15.1)

  The rest of that sentence stays. "A function that may suspend catches the unwind in
  its own frame" becomes "On WebAssembly, a function that may suspend catches the unwind
  in its own frame". The rest of that sentence stays. The sentence "Unwinding stops at a
  task boundary, at the `with_timeout` or `scope` that caused it" is unchanged, and
  already covers native targets: there the unwinding stops at guards, which sit at
  exactly those places (proposal 4.3, step 5).
- **§13.5 "Stack depth".** The whole bullet becomes:

  > **Stack depth.** On WebAssembly, a function that can be reached recursively or
  > through an indirect call compares the remaining stack against a limit in its
  > prologue, and frames of suspending functions count against the task's memory limit.
  > On native targets the guard region of the task's stack does this. Exceeding either
  > panics rather than faulting.

- **§13.5 "C calls".** "**C calls** are ordinary calls on the worker thread's stack."
  becomes "**C calls** are ordinary calls on the calling task's stack on native targets,
  and on the worker thread's stack on WebAssembly." The rest of the bullet stays.
- **§13.6, after the benchmark table, a new paragraph:**

  > On native targets, where tasks run on stacks of their own (Section 13.5), a parked
  > task holds at least the touched pages of its stack and its runtime record. The row
  > "resident memory ... per parked task" is measured and published as it stands, and is
  > a target for the stackless lowering. "Task spawn and switch" is measured the same
  > way.

- **§14, open question 10.** The answer cell, "Stackless. It is the only option that is
  identical on every target. Decided by the milestone 0.3 benchmark gate.", becomes:

  > Settled in 0.5: fixed-size virtual-memory stacks natively, the stackless lowering on
  > WebAssembly (13.5). Programs behave the same on both.

- **§15.2's "Tasks are stackless"** is a record of 0.4 and stays. S6 records the change.

**S2. What counts as an ask cycle** (§7.3 "Cycles"). The ask chain alone does not catch
every cycle. Take actors X and Y:

1. X's method, serving client C1, asks Y.
2. Meanwhile Y's method, serving C2, asks X.
3. Y's ask carries the chain [Y], which does not hold X, so no check fires, and both wait
   for ever.

The runtime today walks the holders and what they wait for (`waits_for_itself` in
`actor.rs`), and it catches this. Replace the sentences from "An ask to an actor already
in the chain" to "an actor asking itself" with:

> An ask would wait for ever when the actor asked is, or can reach, an actor in the
> asker's chain in the *wait graph*. That graph has three kinds of edge:
> - from an actor to the task processing its current message;
> - from a task to the actor it is asking;
> - from a task waiting at a `scope`, or in `all`, `race`, `map_parallel` or `isolate`,
>   to each task it waits for.
>
> Such an ask panics in the asker, with a message naming the actors on the path. This
> catches cycles of any length, including an actor asking itself.

**S3. An ask that runs in the asker's own task** (§7.7 "Actors are not interrupted").
§15.1 already records that in a program of one process, "To ask is to hold the actor,
call the method on its state and let go, on the asker's own thread". Such an asker cannot
stop waiting before the method ends. Add after "the asker stops waiting and the reply is
discarded":

> An asker whose method runs in its own task stops waiting when the method returns. A
> slow method can therefore keep such an asker, and the request it serves, past its
> deadline.

**S4. A bound on live tasks.**
- **In §13.5, a new bullet:**

  > **Task bound.** A process has at most `runtime.max_tasks` live tasks, 10,000 by
  > default, counting the tasks of requests in hand. Starting one beyond that panics, and
  > the message names the setting. Until `koo.toml` exists, the environment variable
  > `KOO_MAX_TASKS` sets it.

- **In §5.9's list of panics**, "a task exceeding its depth limit" becomes "a task
  exceeding its depth limit, or starting beyond the task bound (Section 13.5)".

**S5. `map_parallel`'s limit.** In §7.2, after "`xs.map_parallel(f, limit: 8)`", add:

> A `limit` below 1 is a fault: a compile error when it is a constant, a panic otherwise.

**S6. §15.1 and §13.7, which describe what is built.**
- **§15.1, the passage on cancelled requests.** It runs from "A request of a server is
  cancelled when its client leaves" to "with the second, none.)". It becomes:

  > A request of a server is cancelled when its client leaves and when the time the
  > server gives a request is over, thirty seconds unless `serve` is told otherwise with
  > `timeout:` (10.3). Cancelling it unwinds its handler as Section 7.7 says: its waits
  > end at once, its asks stop waiting (an ask whose method runs on the asker's own
  > thread, when the method returns), and what its frames held is given back. A panic
  > still jumps to where the handler was called, and what the frames it skipped held is
  > abandoned, as for a message that was told.

  The sentence after it, "A request whose time was over is answered 503 ...", stays.
- **§15.1, the sentence on asks.** "and if the wait could never end, because the thread
  that holds it waits in turn for an actor this thread holds, that is the cycle of
  Section 7.3, and panics" becomes "and if the wait could never end, by the wait graph
  of Section 7.3, it panics".
- **§15.1, the passage on side-by-side handlers.**
  - "Until tasks exist, a worker of a server answers requests side by side on its one
    thread:" becomes "A worker of a server answers requests side by side on its one
    thread, each request a task (7.1):".
  - "a worker has 128 such stacks, of which one is kept for its loop, so that 127
    handlers may wait at once" becomes "a worker has 128 such stacks for requests, of
    which one is kept for its loop, so that 127 handlers may wait at once, and more for
    the tasks they start (13.5)".
- **§15.1, the sentence on indirect calls.** "An indirect call tests one bit to learn
  whether it needs a frame (13.5)." becomes "On WebAssembly, an indirect call tests one
  bit to learn whether it needs a frame (13.5)."
- **§15.1, a new entry:**

  > **Settled by tasks.** On native targets tasks run on stacks of their own (13.5). The
  > ask-cycle rule is the wait graph's (7.3). An asker whose method runs in its own task
  > stops waiting when the method returns (7.7). The task bound (13.5) and the
  > `map_parallel` limit (7.2) are new causes of panic. A task under a scheduler nested
  > in an actor's method, whose connection would come only from a handler of its own
  > thread, is given one beyond the pool's size, as such a method is. A task that
  > exhausts its stack panics. The exception is a task that held something the rest of
  > the process would wait for, because it was printing or talking to another process:
  > then the process ends after answering what it has in hand, as for a handler. A client that closes
  > its side of the connection after sending a request is taken to have left, since at
  > the socket that cannot be told from leaving.

- **§13.7, the 0.3 row of the milestone table.** Its first words, "Suspension
  lowering.", become "Suspension lowering, for WebAssembly (13.5).".

## 4. Design

### 4.1 A task and its context

A task is a stack (S1) plus a `Task` record in a new runtime file, `task.rs`. A `Task`
holds:

- **Its `thread::Thread` block.** This is where today's per-stack state lives: guards,
  held actors, the last SQL result, the JSON state.
  - Blocks now come from a table that grows in chunks, so their addresses stay fixed,
    with a free list. Today the table is fixed at `MOST_THREADS = 256` and never reused.
  - Actor holder ids, `THREADS` (today a static `[_; 256]`) and `waits_for_itself`
    (today a loop over `0..=MOST_THREADS`) all use the chunked table.
  - A block goes back on the free list only when its task has ended. By then the task
    holds no actor: `koo_actor_recover` gives held actors back on a panic, and 4.3's
    guards do the same on cancellation.
  - **Two counts, kept apart.** The count of blocks no longer serves as the budget for
    OS threads. Today `thread::room()` and `a_place_to_spare` both read `THREAD_COUNT`.
    Task blocks would use up the room meant for actor threads, so OS threads get a count
    of their own.
- **The context of §7.7:**
  - a stack of deadlines, the task's own and then one per `with_timeout`;
  - the cancellation cause, if any, which names the boundary it stops at (4.3);
  - the trace record (today's request name from `X-Request-Id`, or a generated one);
  - the ask chain.
- **A link to its scope, and its outcome:** success, error, panic or cancelled.

**What a spawned task inherits.** It gets its parent's effective deadline, its trace
record and its ask chain ("directly or through tasks they started", §7.3), and no cause.

**`task.context()`** returns a snapshot, `task.Context`, with §7.7's three methods:
`deadline() -> Time?`, `remaining() -> Duration?` and `trace_id() -> string`.

### 4.2 Where a task runs

**A scheduler per thread.** Today's scheduler is process-wide state in `http.rs`
(`PLACES`, `HERE`, `CURRENT`, `QUEUE`), and only the server thread runs it. It becomes a
`Scheduler` value in `task.rs`, one per thread that needs one, reached from the thread's
block. The parts are unchanged:
- `go_to` switches stacks; `wait_in_place` and `pause_in_place` suspend;
- events are tagged by serial;
- timers are clamped to deadlines.

`http.rs` keeps parsing and connections, and asks its thread's scheduler for places.
Four fixed sizes go:
- **`PLACES`**, a `[Place; 128]` array, grows in chunks. `MOST_PLACES = 128` remains the
  bound on *requests* in hand.
- **The event tag**, which holds the place in 8 bits (`e.tag & 0xff`), is laid out
  afresh in its 64 bits:
  - the top byte is 0x7f, the top byte of `PLACE` today;
  - then a 24-bit serial;
  - then a 32-bit place.

  Neither other kind of tag can have that top byte:
  - a connection's tag has a top byte from 0x00 to 0x3f, because its generation is masked
    to `0x3fff_ffff`;
  - `LISTENER` is `usize::MAX`.

  `event` tests the top byte instead of comparing with `PLACE`.
- **`Turns`**, today 128 waiters, becomes a queue linked through places, with no bound.
  - Its entries name (scheduler, place), not a bare place number.
  - Every way out of a wait unlinks the place: being given a turn, cancellation, timing
    out, and the restoring that a guard does after a panic (4.3, step 5), which
    `pg::abandon` and `net::abandon` are part of. Today a stale entry simply expires
    (`Turns::mine`), and a reused place would corrupt a linked queue.
  - `give_turn` can wake a place on another thread's scheduler. Each scheduler has a
    wake descriptor in its kqueue or epoll set, an `EVFILT_USER` event or an `eventfd`,
    and a turn given across threads is posted to it.

**The rule.** A task started by `spawn`, `all`, `race`, `map_parallel` or `isolate` runs
on the thread that started it:
- **When the starting task holds no actor** (in a server worker, today's `may_leave()`),
  the new task is one more place of that thread's scheduler. In a worker, a handler's
  children share the event loop with other requests: a handler waiting for three
  upstreams waits for all three at once and keeps no worker busy.
- **When the starting task holds an actor, or its thread has no scheduler** (`main`, an
  actor's mail thread, a supervisor's answerer thread), the scope runs a *nested
  scheduler*: one with its own kqueue or epoll. Until the scope ends it runs only the
  scope's own block, which is its first place (4.8), and the scope's tasks and their
  descendants. It is then kept for the thread's next scope.

**Nested schedulers and pools.** While a nested scheduler runs, the thread's outer
scheduler, if it has one, is frozen. Its parked handlers may hold pool connections that
only they can give back.
- `waits_elsewhere(holder)` (`http.rs`, `pg.rs`) asks about the task that holds the
  connection being waited for. It becomes true also when that holder is parked on a
  frozen outer scheduler of the asking task's thread. The asker is then given one
  connection beyond the pool's size, the rule §15.1 already states for a method of an
  actor in a server of one process. Only a holder that is frozen counts, so siblings
  under the nested scheduler, which keep running, take turns as usual.
- A whole worker of a server of one process stalls for the length of a fan-out inside an
  actor method, as it stalls today for any wait in one. The book says so.

**Why one thread.** Tasks that share a thread run one at a time, so the values they
capture need no atomic counts and the scheduler needs no locks (`fiber.rs`: "Nothing
runs at the same time as anything else").
- **What a program loses:** two things, both stated in the README.
  - A computation in a task holds back the other tasks of its thread, as a computing
    handler holds back its worker today.
  - `map_parallel` runs waiting work at once, but not computing work on several
    processors. A server still uses every processor, one worker per core, and actors
    still run on every core (book §9.5).
- **What stays possible:** a later proposal can spread tasks over threads and add §7.1's
  fairness. To keep that open, a task's captured values and its result are frozen when
  they cross a task boundary, as §5.8 requires. Frozen values already have atomic counts.

### 4.3 Cancellation is unwinding

**Today nothing unwinds:**
- a handler past its deadline is handed errors (`cut_short`), and after 10,000 of them is
  `longjmp`ed out (`MOST_CUT`);
- an ask after its grace is `longjmp`ed out (`leave_if_out_of_grace`);
- what the abandoned frames held is never freed.

**Mechanism: forced unwinding through cleanup landing pads, stopped at guards.**

**1. The *may unwind* bit.** The compiler computes one bit per function, bottom up. It is
set when the function:
- contains a loop;
- can be reached recursively;
- calls a runtime primitive that waits;
- makes an indirect call;
- or calls a function with the bit set.

This is wider than §13.5's "may suspend" bit, because loops and recursion are
cancellation points. Like *may keep*, it is a summary per function, stored in the
package's interface file, so a call into another package knows whether it needs an
`invoke`.

**2. Landing pads.** In a function with the bit set, every call to a function that may
unwind is an LLVM `invoke`. Its unwind destination is a cleanup pad that:
- runs the drops an early return at that point runs (`cleanup_from` in `llvm.rs`, which
  every `?` already uses, temporaries included);
- then `resume`s.

Pads are emitted by their own emitter, since `cleanup_from` writes into the current
block. They are shared among calls with the same scope depth and the same drops, so code
grows with scopes, not with calls times slots.

Two invariants this relies on:
- **A value moved into a call is owned by the callee from the moment of the call.**
  Today a moved scalar is zeroed before the call. A moved aggregate is passed by its
  slot's address and zeroed only after the call (`emptied`, `exprs.rs`), so a pad that
  ran while the callee unwound would drop it twice: once in the callee, once in the
  caller.
  - So before an `invoke`, a moved aggregate is copied into an argument slot that no
    scope of the caller owns, and its own slot is zeroed. The callee gets the argument
    slot's address.
  - Calls that cannot unwind keep today's code. Dropping a zeroed slot does nothing.
- `may_exit` (`exprs.rs`) decides whether a result may be built in place in the caller's
  storage, and it learns that a call that may unwind is an exit. Otherwise a half-built
  value could be left in storage that a pad then drops.

**3. Checks.** Loops in a function with the bit set, the prologue of every function
that can be reached recursively or calls a function value, and the point after every
intrinsic that waits, load one process-wide word, `koo_pending` (a relaxed atomic load
of a global, with no thread-local access), and branch. A loop does not check on every
pass: one that counts is cut into strips of 1024 passes with the check between them, so
that its inner loop is what it would be without unwinding, and any other loop counts
down 1024 passes to a check. (A check on every pass cost `matmul` 82%, by keeping its
inner loop from being vectorized.)
- **What `koo_pending` counts:** the tasks, in the whole process, that are running and
  have a cancellation not yet delivered. It is zero almost always.
- **When it is not zero,** the check calls `koo_cancel_point()`. That reads the current
  task from its thread's block, re-checks the cause, and the deadline against the clock,
  so a cause set for another task, or a stale one, is ignored. It then answers whether to
  unwind (step 6).

**4. Raising.** Raising always happens in a Koo frame.
- When `koo_cancel_point()` answers yes, compiled code calls `_Unwind_ForcedUnwind` with
  the runtime's stop function.
- A waiting primitive does not raise itself. It returns a status, `Waited::Cancelled`,
  and the prelude wrapper that called it raises.
- So unwinding only ever crosses Koo frames. The runtime is Rust, compiled `panic =
  abort`, and is never unwound through.
- Rust calls back into Koo in four places. Each has, as its first Koo frame, a guard
  that takes every cancellation and never raises it on (step 5):
  - `place_begins` calls `h__loop` (`http.rs`), with the guard at `prelude.koo` line 2369;
  - the mail runner calls `a__job` (`actor.rs`), line 2020;
  - `answer_taken` calls `a__serve_remote`, line 2032;
  - the scheduler starts a task by calling `a__task`, a new entry the compiler
    generates, whose guard is its first statement.

**5. Guards are where unwinding stops, and boundaries are guards.** A guard is a
`__guard()` region: a `setjmp` buffer on the thread block's guard stack, as panics use
today.
- **Who installs one:**
  - every task entry (`a__task`) and the three existing entries, which are the
    *outermost* guards;
  - every `scope`, including those that `all`, `race`, `map_parallel` and `isolate` open;
  - every `with_timeout`;
  - every local ask, around the method.
- **The body is its own function.** The code a guard protects is compiled as a function
  of its own, called by a small wrapper that holds the `setjmp` and nothing else:
  - a scope's block, by the block-lambda machinery of §5.7, which already gives a block
    the addresses of the enclosing variables;
  - `with_timeout`'s `f`, which already is one;
  - the method call of a local ask.

  So no Koo value lives in the frame the `longjmp` returns to. That frame has nothing to
  drop, and no slot whose value a register might hold across `setjmp`. The wrapper is
  `noinline`.
- **How a guarded body leaves early.** A lambda cannot `return` from the function around
  it, or `break` out of a loop around it (`check/lambdas.rs`). A guarded body can, so it
  is compiled with an exit protocol rather than as a plain lambda.
  - The body returns a small exit code:
    - *normal*;
    - *return*, with the value already written to the enclosing function's result slot,
      whose address the body is given;
    - *fail*, with the error written to a slot the same way. A `?` on an error is a
      *fail*; a `?` on `none`, in a function that returns an optional, is a *return* of
      `none` (§6.4);
    - *break* or *continue*, each naming one of the loops around the guarded construct.
  - **What the wrapper does with the code:**
    - on *normal*, a scope's wrapper joins its tasks;
    - on any other code, it first cancels them and then joins (§7.6: "cancels its tasks,
      waits for them, then leaves");
    - a `with_timeout`'s wrapper pops its deadline.

    Then the enclosing function acts on the code: it returns, fails, breaks or continues,
    running its own drops as any early exit does.
  - **Which outcome the scope reports** when a task fails as well is settled in 4.8.
  - **If a task panics during that join,** the panic wins. The value or error already
    written to its slot is dropped, and the panic goes on. A task that is merely
    cancelled records the outcome *cancelled*. That is not a failure, and it never
    replaces the exit code.
  - **`spawn` blocks never use this protocol.** They are `a__task` bodies, and the
    checker rejects `return`, `break` and `continue` in them (4.5). A `?` or `fail` in
    one ends its task with that error.
  - **Outlining is code generation only.** A scope's block is compiled with the
    block-lambda machinery, but it is checked as the plain block §5.7 says it is. None of
    the checker's rules for lambdas applies to it, including §15.1's exclusivity rule for
    a block given to a `var` call.
  - `with_timeout`'s `f` needs none of this. It is a block lambda, and as in every
    lambda today, `return` in it returns from the lambda.
- **What each records at entry:** how deep the context's deadline stack and ask chain
  are, which actors are held, and its place in `Turns` if any.
- **`__guard()` answers one of three things:** entered, panicked or cancelled. Today it
  answers a bool. The cancelled answer never calls `koo_actor_recover`, which sets
  `LEAKED`, because nothing was skipped: the pads have run.
- **The stop function** lets the unwinder run every pad between the raise and the
  innermost guard's frame, then `longjmp`s into that guard.
  - The wrapper is one C function, `koo_guarded` (`koo-rt/src/unwind.c`), which calls the
    body through a helper that is never inlined. The helper records its own return
    address, which is where every frame of `koo_guarded` goes on after its body. The
    stop function stops at the first frame whose instruction pointer is exactly that
    address. The unwinder goes from the inside out, so the first such frame is the
    innermost guard's.
  - Two other ways of knowing the frame were tried in compiler output and fail. The
    frame's address as `__builtin_dwarf_cfa()` gives it is, on arm64, 16 bytes from the
    address the unwinder gives the same frame. And the function start the unwinder
    reports is, on macOS, the start of the first of a run of neighbouring functions with
    the same unwinding rules, which the linker keeps as one entry.
  - Reaching the end of the stack without a match aborts with a message. That is a fault
    in the runtime, since every task's first Koo frame is a guard.
- **The guard restores what it recorded** and gives back actors taken since. Then:
  - **A scope's guard first cancels its tasks and joins them, whatever the cause.** No
    task outlives its scope (§7.6, §7.2), and none writes into a frame that is gone.
    Then, if one of its tasks failed or panicked first, the scope fails with that error
    or panics with that panic.
  - **A `with_timeout` whose own deadline is the cause** fails with `Timeout`. When
    several deadlines have passed at once, or two are the same instant, the outermost is
    the cause, so "Cancellation that comes from further out passes through both".
  - **An outermost guard takes the cancellation:**
    - `h__loop`'s answers 503 for a deadline, or logs 499 for a client that left (4.7);
    - `a__task`'s records the task as cancelled, which its scope already knows;
    - `a__job`'s and `a__serve_remote`'s are never reached by a cancellation, because an
      actor's message is processed while its actor is held, and step 6 holds every cause
      off until then. If one is reached anyway, that is a fault in the runtime: it is
      reported as a panic is, and the message counts as done.
  - **Any other guard raises again** from its own frame, so unwinding goes on to the
    next guard.
  - **Before stopping an unwinding,** a `with_timeout` or scope guard works out the
    cause again: it reads the word, and compares the stacked deadlines with the clock
    (step 7). If the cause is now aimed further out, the guard raises again instead of
    stopping.
- **Panics** arrive at the same guards by `longjmp`, as today, and the guard does the
  same restoring. A scope's guard then cancels and joins its tasks, and the panic goes
  on. So a panic in a scope's own block never leaves its children running.

**6. Holding off.** `koo_cancel_point()` answers no in two cases:
- while the task is cleaning up, that is, between the raise and its guard;
- for a cause whose boundary is outside the outermost actor held by the task *or by any
  of its ancestors*.

**Held floors.** When a task takes an actor, it records a *held floor*: the depth of its
boundary stack at that point. A task started inside a held method inherits the floor of
its parent.
- No cause aimed outside the floor is ever written to the word of a task below one. For
  such a task the watcher publishes no connection and no deadline from outside the
  floor.
- A cause from inside the floor is written as usual: a scope or `with_timeout` in the
  method, a sibling's failure, or a `race` win.
- So a disconnect or a request deadline cannot reach a task running inside a held
  method, whether that is the method itself or one of the tasks it started.

A cause whose boundary is inside the held method, such as a `with_timeout` or a scope in
the method, does unwind, to that boundary. A wait made in the held method is clamped only
to the method's own deadlines. It does not return `Waited::Cancelled` for a cause that is
held off: the cause waits for the method to end. A local ask saves the asker's deadline stack
and runs the method with none: §7.7 says "An actor method carries the asker's trace
record but not its deadline". It restores the stack when the method returns. Then it
checks the restored deadlines against the clock. A deadline that passed during the
method, and a cause that was held off, may both be pending. The outermost of them is the
cause, by step 7's rule, and it is delivered there (S3).

**7. Delivery.**
- **A suspended task** is woken with `Waited::Cancelled` (today's `late` path in
  `give_up`). Its wrapper raises.
- **A running task** can only be reached by the *watcher*, a per-process thread started
  on first need after `fork` (the pid check `pg.rs`'s statement stopper uses). No other
  task of its thread runs while it computes.
  - Each OS thread that runs tasks publishes, in a record of its own, the serial of the
    task it is running, that task's effective deadline, and for a request its
    connection. These records are one per OS thread, not one per task, so the watcher
    scans as many as there are threads. This covers scheduler threads, `main` and actor
    threads alike.
  - Every 10 ms the watcher reads each record, seqlock style:
    1. it reads the serial;
    2. it reads the deadline and the connection;
    3. for a request, it peeks the connection;
    4. it reads the serial again, and stops if it changed.

    The peek is `recv` with `MSG_PEEK | MSG_DONTWAIT`, which reads nothing. It comes
    before the second serial read, so a descriptor closed and reused meanwhile shows as
    a changed serial.
  - **A client has left** when the peek reports end of stream with nothing buffered.
    This is the test `event` in `http.rs` applies today, with the same two consequences:
    - a client that half-closes after sending its request is taken as gone;
    - bytes it pipelined before leaving hide the end until the handler reads them.
  - **On a hit, the watcher sets the cause** in the task's word by the rule below. So a
    computing task is cancelled within 10 ms of its deadline or its client's disconnect,
    at its next back-edge.
- **The cause word.** Each task has one atomic word of (serial, cause, counted). Every
  cause names the boundary it stops at.
  - **The outermost cause wins.** A new cause is written only when the word holds no
    cause, or one whose boundary is nearer than the new one's. Otherwise the word is left
    as it is. The write is one compare-and-swap that expects the serial read before. So a
    task that has ended, or a new task in a reused block, is never touched.
  - **The watcher's writes are counted.** When the watcher writes a cause and *counted*
    was off, it sets it and increments `koo_pending`. When *counted* was already on, it
    leaves it on and the count as it is.
  - **Every other cause is written with *counted* left as it was:** a disconnect seen by
    `give_up`, a scope cancelling its tasks, a `race` winner, a deadline found by the
    scheduler. These are only ever written by the thread the task runs on, while the
    task is not running. The only way to reach a running task is the watcher, and the
    watcher counts.
  - **Lowering the count.** The count is lowered only when a word whose *counted* bit is
    set is cleared: when its cause is delivered, when its task ends, or when
    `koo_cancel_point()` rejects it because its boundary is gone. Whoever clears the
    word lowers the count, once. So the count never drifts.
  - **At delivery the cause is worked out again.** `koo_cancel_point()`, the check on
    every resume, and a guard about to stop an unwinding (step 5) all do the same: they
    compare each deadline on the task's stack with the clock. When one has passed, and
    no cause is stored or the stored one is nearer, that deadline is the cause. So an outer deadline that
    passes after a nearer cause was set wins at once, without waiting 10 ms for the
    watcher.
  - **So a cause from further out is never lost behind a nearer one.** A sibling's
    failure, a `race` win, or a disconnect that comes while a `with_timeout`'s deadline
    is pending replaces that deadline in the word, and the unwinding passes through the
    `with_timeout`, as §7.7 says.
  - **Every resume checks the word.** When the scheduler switches to a task whose word
    holds a cause, the wait it resumes from returns `Waited::Cancelled`, whether the task
    was Waiting or already Ready with `Came`. A Ready task therefore never resumes into
    computing with a cause it has not seen.
- **While a counted cause is held off** (step 6), the count stays up, and back-edges on
  other threads take the slow path. That costs a block read and a compare, and lasts only
  as long as the held method.

**8. Panics still jump.** Panics `longjmp` to the nearest guard, as today. What the
frames they skip held is still not freed, as today. Making panics raise through the same
pads is a follow-up: the runtime's own panics would first have to be raised from Koo
frames.

**9. The cleanup window.**
- In this proposal cleanup is pads that drop values, and the runtime closing sockets.
  Neither suspends.
- The 5 s window of §7.7 is implemented as a deadline that a wait made while cleaning is
  clamped to, ready for `defer` and resources.
- A scope's join while unwinding is neither a `close` nor a `defer` body, so it is not
  cleanup in §7.7's sense, and the window does not cut it. Its tasks' own unwinding
  bounds it, and S3 bounds a local ask in one of them.

**10. Personality and linking.**
- **Personality:** `koo_personality` is the C file `unwind-spike/personality.c`, about
  forty lines that read LLVM's call-site table and install cleanup pads. It never
  catches, so it needs no type tables.
  - It is embedded in `koo` beside the runtime, and compiled by the same clang that links
    the program, for the program's target.
  - It is the code the spike ran, on every target. Nothing is rewritten in Rust.
  - It reads the pointer encodings LLVM emits in call-site tables: uleb128, udata4,
    sdata4, 8-byte, and their pc-relative forms. On any other format, any other base, or
    an indirect pointer (the bit 0x80), it writes a message and aborts, rather than
    guessing.
- **macOS:** the unwinder is in libSystem.
- **Linux, glibc:** libgcc's unwinder comes with clang's link, `-static` included.
- **`--target linux-*`** uses the Rust toolchain's `self-contained` musl directory, which
  holds `libunwind.a` beside the `libc.a` that `build.rs` already takes. It joins
  `PARTS`, `LIBRARIES`, and `parts!`, whose array grows from 7 to 8.
- **Native `--static` on a musl distribution** links the system's static unwinder. On
  Alpine 3.22, `clang` and `musl-dev` alone link it, dynamically and `--static`, since
  clang's own dependencies bring it; on Debian, the same holds in the `koo-dev` image.
  So no new error is needed, and none is built.

**What the spike shows.** `unwind-spike/` has three frames, each with a cleanup. They are
compiled to LLVM IR, and their personality is renamed to `koo_personality` from
`personality.c`, the file the build will ship.
- A loop in the innermost frame raises a forced unwind.
- A stop function lets it run the three cleanups, then `longjmp`s to a `setjmp`
  boundary.
- All of it runs on an `mmap`ed stack of 8 MiB with a guard region, as a task's does.

The frames are compiled at `-O3`. The stop is an exact match on the boundary's CFA. It
printed the three drops, stopped at the boundary, and exited 0 on:
- macOS arm64, with libSystem's unwinder;
- Linux arm64 with glibc, dynamic and `-static`, with libgcc's unwinder;
- Linux arm64 with static musl, with Rust's `libunwind.a`, linked as `--target` links,
  with `libkoo_rt.a` supplying the compiler's builtins;
- Linux x86-64 under emulation, in the same three configurations.

Three mutation controls each make it fail:
- a wrong boundary aborts;
- a stop function that never stops aborts;
- a personality that installs no cleanups prints no drops.

`run.sh` gives the commands. What the spike does not show is IR produced by Koo's own
compiler, and a stack made by `fiber::new_stack` rather than by `pthread_attr_setstack`.
Phase 0 begins with both.

**What Phase 0's first step showed.** With `KOO_UNWIND=1`, every call between Koo
functions is an `invoke`, and every loop checks `koo_pending`. A server's handler, on a
stack from `fiber::new_stack`, was cancelled inside a loop; a recursive one was cancelled
six frames deep. It answered 503, and the server ended with nothing left allocated
(`KOO_LEAKS`). This held on macOS arm64, Linux arm64 native and `--static`, and
`--target linux-arm64` and `--target linux-x86-64`, at `-O0` and `-O3`. A sweep cancels
one request after another at each check in turn, through `x = f(x)`, loops that push,
closures, `match`, `?` in the middle of an expression, `else` and recursion, and leaves
nothing allocated and nothing freed twice under AddressSanitizer. Mutation controls:
- a personality that installs no pads leaks;
- passing a moved value from a slot the caller still owns is a use after free;
- a guard that is not recognized aborts;
- a handler that never waited ran on the thread's own stack, as the trace says.

The stop is not the exact CFA match the spike used, for the reasons in step 5.

**Fallback.** If a target cannot be made to work, the compiler uses the alternative
§13.5 permits: a hidden flag that every call to a function that may unwind tests. It
needs the same bit, the same drops and the same guards, so no work is lost.

### 4.4 Waiting functions and connections

| Wait | On `Waited::Cancelled` (new) |
| --- | --- |
| `sleep` (`koo_sleep`) | Returns cancelled |
| HTTP client (`client.rs`) | Closes the connection, since only a fully read answer is kept, as today |
| `std/sql` (`pg.rs`) | Hands the statement to the stopper thread (`stop_statement`: a CancelRequest with the connection's backend key), then closes the connection, which also ends any transaction it held. The stopper's queue, `STOPS`, today 64 entries with the rest let run, grows without bound |
| `std/net` (`net.rs`) | Marks the connection broken, so `koo_net_give` closes it |
| Pool waits (`check_out`, `Turns`) | Leave the queue at once. A waiter that was already given its turn passes it on (`give_turn` to the next waiter), so a connection given back is never left idle while others wait |
| Taking a held local actor (`koo_actor_take`) | Leaves the wait. The message was never begun |
| Remote ask (`actor.rs`) | Closes the ask's connection (4.6) |

In every case the function then returns cancelled, and the prelude wrapper raises.

**Outside a scheduler.** Waits in `main`, and in actor threads with no scope, block their
thread as today (`Waited::NotHere`). They clamp their timeout to the task's effective
deadline, and report a deadline that passed as cancelled. Together with the watcher,
that makes `with_timeout` work in `main`.

**The libraries' own limits are unchanged and are still errors.** These are the HTTP
client's thirty seconds, `pg`'s patience and `net`'s time limit; they fail with their
`TIMEOUT` kind, as now. Only the context's deadline, the request's own or a
`with_timeout`'s, cancels.

### 4.5 The constructs

| Construct | Checker | Behavior |
| --- | --- | --- |
| `with_timeout(d, f)` | §4.10's signature. `f` is a block lambda (§5.7). The result is `T ! E \| Timeout`, where `Timeout` is a prelude error with no fields | Pushes the deadline `min(now + d, current)` and installs a guard, then calls `f`. No task. If `f` returns before a cancellation point after the deadline has passed, its own result stands |
| `isolate(f)` | §5.9's signature, `f: take resource fn() -> T ! E`. With no resources yet, every closure qualifies. The result is `T ! E \| Panic` | One task, under a guard that turns a panic into `Panic { message, stack }`. `stack` is the logical stack that the panic report prints today. Cancellation passes through |
| `all(e1, ..., en)` | 2 to 8 arguments; each is a closure that captures by value. The result is a tuple; the error set is the union | A scope with one task per argument. Results go to slots in the caller's frame. The first failure in time cancels the rest and is returned |
| `race(e1, ..., en)` | The same, and every argument has one success type | The first success cancels the rest. If all fail, the error of the last to fail |
| `xs.map_parallel(f, limit: 64)` | `f` is a closure. The result is `[U] ! E`. A constant `limit` below 1 is an error (S5) | At most `limit` tasks at once, started and collected in element order. The first failure in time cancels the rest |
| `xs.map_parallel_settled(f, limit: 64)` | The result is `[U ! E]`, a list element the compiler already supports | The same, but failures never cancel. A panic does, as for any task (§5.9) |
| `scope { ... }` | The error set is the union of its `spawn` blocks' and its own block's | Runs its block in the current task, then joins. A task's failure or panic cancels the others and the scope's own block, joins, then fails or panics in the owner; when several fail, the first in time wins. Leaving the scope's own block early by `return`, `fail`, `?`, `break` or `continue` cancels the tasks, joins, and then leaves |
| `spawn { ... }` | Must be inside a `scope`, which includes inside a block lambda in it, since a block cannot outlive its call (§5.7), but not inside a closure. Directly in an actor method, outside any scope: an error, "not built yet". `return`, `break` and `continue` leaving the block are errors, and so is assigning a captured variable (today's closure error) | A task whose block is a closure |

A panic in a task of `all`, `race`, `map_parallel` or `scope` cancels its siblings and
continues in the owning task (§5.9).

`std/task` joins `check.rs`'s package list with `context()`. In runtime mode the prelude
gains `Timeout`, `Panic`, `with_timeout` and `isolate`, as §4.1 lists. The "tasks are
not supported by this compiler yet" errors in `check.rs` and `check/calls.rs` go, except
for the cases above.

### 4.6 Actors asked from tasks

**In one process** (the method runs in the asker's task):
- The ask installs a guard (4.3, step 5) and pushes the actor onto the task's chain.
- It checks the wait graph of S2. That is `waits_for_itself`, with one new kind of edge:
  a task waiting at a join waits for each task it is joining.
- An ask whose path leads back to the asker panics, naming the actors.
- Cancellation: 4.3, step 6, and S3.

**Across processes** (a server's actors live in the supervisor):
- Each ask already has a connection of its own (`connection()` in `actor.rs`). Asks from
  three tasks of one handler are therefore three connections, waited on at once by the
  scheduler, with no change.
- **The ask frame gains one field, the trace record.** The supervisor runs the method
  with the asker's trace record (§7.7).
  - The frame needs no ask chain. Every actor of a server of several processes lives in
    the supervisor (§15.1), so a worker's tasks never hold an actor, and their chain is
    always empty. The supervisor starts the method's chain with the actor (§7.3).
  - Both ends are one binary, forked from one process, so the frame needs no version.
- Cycles that cross processes run through the supervisor's actors, whose wait graph is
  all in one process.
- **Cancellation closes the ask's connection,** and the supervisor already does what §7.7
  says:
  - a message still queued (`HELD_UP`) is dropped unprocessed;
  - one being processed (`BUSY`) becomes `GONE`, runs to completion, and its reply is
    not sent.
- **The 1 s ask grace (`ASK_GRACE`) goes,** since §7.7 says the asker "stops waiting".
  `leave_if_given_up`, `leave_if_out_of_grace`, `cut_short` and `MOST_CUT` go with it.

### 4.7 The request is a task

`h__loop` runs each handler as a task under its existing guard. The place's deadline,
and the disconnect that `shut()` and `give_up()` detect, become the task's cause. So does
the watcher's peek (4.3, step 7).

| What happens | Today | With this proposal |
| --- | --- | --- |
| Deadline passes while waiting | The wait fails; the handler sees a `TIMEOUT` error and may go on | The handler unwinds; 503, as today |
| Deadline passes while computing | It runs to its end; then 503 | It unwinds within 10 ms; 503 |
| Client disconnects | The handler sees errors; 499 logged | It unwinds; 499 logged, as today |
| What the handler held | Not freed | Freed by the pads |

The answer, its log line and the status codes do not change. What changes is that code
after the deadline no longer runs, which is §10.3. A handler that caught the deadline's
`TIMEOUT` to answer something else now answers 503. The book, and the tests that showed
the old behavior, change with it.

### 4.8 Across tasks

**A cause never names a boundary of another task.** Each task's boundaries are its own:
its entry, and the scopes and `with_timeout`s on its own stack. Cancellation crosses from
one task to another only by structure:
- **Down.** When an unwinding reaches a scope's guard, the guard cancels each of its
  tasks with a cause aimed at that task's entry, and joins them (4.3, step 5). Their own
  scopes do the same in turn.
- **Up.** A task's outcome reaches its scope, and the scope acts as 4.5 says.
- **A scope never completes normally after a cancellation it did not send.** A task can
  end *cancelled* by a cause that did not come from its scope: an inherited deadline, or
  a disconnect the watcher saw.
  - **A deadline needs no write.** The task's deadline is a copy of the owner's
    effective deadline, so the owner holds the same instant on its own stack. When the
    owner resumes from its join, it works out its cause again (4.3, step 7) and finds
    the passed deadline at the boundary that holds it.
    - When that boundary is a `with_timeout` in the owner, the `with_timeout` fails with
      `Timeout`, as §7.2 says. An example is `with_timeout(200ms, () -> all(a(), b()))`
      while `a` computes.
    - Otherwise the deadline goes on outward, to `h__loop`'s 503.
  - **A disconnect is written up.** The task's thread writes a disconnect cause to the
    scope's owner, aimed at the owner's entry, before it wakes the owner. That is a write
    on the owner's own thread while the owner is not running, which 4.3 step 7 allows.
    In the owner's turn the same rule carries it up to the request's task, whose
    `h__loop` guard logs 499. A disconnect cancels the whole request, so it passes
    through every `with_timeout` on the way, as §7.7 says of cancellation from further
    out.
  - **Either way the owner unwinds from its join,** and never reads the slot the
    cancelled task left unwritten.
  - **As a second line of defence,** suppose a join finds a task ended *cancelled*, but
    the owner has no cause, neither in its word nor from its deadlines worked out again.
    That is a fault in the runtime. It is reported as a panic is, and the scope does not
    complete.
- **Inherited deadlines.** A spawned task's copy of its parent's effective deadline is
  aimed at its own entry. When it passes, the task ends *cancelled*. The parent, which
  holds the same deadline, is woken by its own timer at the join, unwinds, and its scope
  guard cancels and joins whatever is left.
- **The request's connection.** A task started under a request carries the request's
  connection in its context. Its thread's record publishes that connection while it
  runs (4.3, step 7). When the watcher sees the client gone, it writes one cause, to the
  running task, aimed at its entry. That task unwinds at its next back-edge and ends
  *cancelled*.
  - **The request's own task learns of it through the next rule,** not from the event
    loop. When the cancelled task ends, its thread writes the cause to the task's owner,
    and so on up to the request's task. None of this depends on the connection's
    readiness event, which may be one-shot and already spent, or paused.
  - **When no task of the request is computing,** the disconnect is seen as it is today,
    by the loop (`event` and `shut()` in `http.rs`), and `give_up()` sets the request
    task's cause and wakes it.
  - Either way, the request task's scope guard then cancels the remaining tasks, those
    waiting on I/O included, and joins them. `h__loop` logs 499, as 4.7 says.
  - So the watcher only ever writes to a running task, as 4.3 step 7 says.
- **Held floors.** A task under a held floor (4.3, step 6) inherits no deadline from
  outside the floor, because the method starts with none. It may inherit one from a
  `with_timeout` inside the method. Its record publishes no connection. Its
  owner holds the actor, so the owner does not unwind, and its scope does not cancel it
  from outside. So no cause from outside the held method can reach it by any of these
  paths.

**The owner's block is a place of the nested scheduler.** When a scope starts a nested
scheduler, the code that is running, which is the scope's own block, becomes that
scheduler's first place. It runs, and waits, alongside the scope's tasks, which is what
§7.6's example needs: the owner receives from a channel while workers send to it.

**A task's stack overflow.**
- `stack_signal` (`thread.rs`) today lands only a server's handler or an actor's
  message, through `http::landing()` or `actor::landing()`. It gains `task::landing()`,
  asked first.
- A spawned task that runs into its guard region is resumed at its `a__task` guard as a
  panic, "stack exhausted", on a stack with room. This is the policy handlers have today,
  including its exception: if the task held something the rest of the process would
  wait for, and `actor::quiet()` is false, the process ends after answering what it has
  in hand.

**Result slots.**
- The slots of `all`, `race` and `map_parallel` are ordinary temporaries of the function
  that calls them, zero-initialized and owned by its scope, like any temporary
  (`temp` in `llvm.rs`). Tasks write into them through their addresses, so they live in
  memory, never in registers.
- No flags are needed. A slot that was never written is zero, and dropping it does
  nothing.
  - On success the values move out into the result, and their slots are zeroed.
  - On failure, or when the function unwinds, its usual drops and pads drop whatever
    was written.
  - The guard's wrapper frame holds none of them, so 4.3 step 5 stays true: no Koo value
    lives in the frame the `longjmp` returns to.
- A `race`'s losers that finish after the winner write nothing: their results are
  dropped where they are made.
- `map_parallel_settled` writes every outcome, success or failure, and its list owns
  them.

**Which failure a scope reports.** Tasks that share a thread run one at a time, so their
outcomes are recorded in a total order. That order is "first in time".
- A task's failure is recorded when the task ends.
- The scope's own block's *fail* or *return* is recorded when the body returns its exit
  code.
- The first failure recorded is the one the scope reports. A failure that comes after it
  is dropped, and so is an exit code that comes after it, other than a panic, which
  always wins (4.3, step 5).
- So when a task fails first and the scope's own block then reaches `fail` before a
  cancellation point, the task's error is the one reported.

**What the compiler emits for unwinding.**
- Every Koo function gets the LLVM `uwtable` attribute, so the unwinder can walk any Koo
  frame.
- Functions without the *may unwind* bit are also `nounwind`.
- Compiler-made glue (drop, freeze and copy functions) has no checks and is `nounwind`.
  It loops, but it never raises, and pads call it.
- Today the compiler emits neither attribute.

## 5. Phases

**What every phase must do before it lands:**
- the full Mac suite and the Linux headcheck pass;
- CI is green on all three runners;
- the book is regenerated with `KOO_BLESS=1`, and the README rows are updated;
- every new check has a mutation control;
- an independent reader reviews the phase before it is pushed.

**Order.** A phase builds everything that its own behavior needs, and lands the spec
changes that become true with it. No phase relies on a later one.

### Phase 0: unwinding, and the request as a task

**Builds** (as built; each item says where it differs from Section 4):
- The *may unwind* bit (`llvm/unwinds.rs`), the pads, the checks and `koo_pending` (4.3,
  steps 1–4). The bit also counts glue that writes, compares or hashes a value, when a
  function of the program's own that glue may call may unwind. Checks are cheaper than
  step 3 says: a loop that counts is cut into strips of 1024 passes with the check
  between strips, and any other loop counts down 1024 passes to a check. So a computing
  task is reached within 10 ms of its cause plus at most 1024 passes of its innermost
  loop.
- `koo_personality`, the stop function and the guard wrapper, `koo-rt/src/unwind.c`, and
  `libunwind.a` in the Linux parts (step 10).
- `uwtable` on every Koo function and on glue, and `nounwind` on functions without the
  bit. Glue is not `nounwind`: it may call the program.
- The cancellation word lives in the thread block that each request's place already has,
  not in a `Task` record: a serial and a cancelled bit, written by compare-and-swap. The
  deadline stack, the held floor and the trace record come with `task.rs` in Phase 1,
  where there is more than one task to a place.
- One guard that a cancellation stops at, `koo_guarded`, around the handler in `h__loop`.
  It answers three ways, and on a cancellation gives back the pool connections the
  frames below had taken (`net::abandon`, `pg::abandon`), which no pad can, since they
  are not values. `a__job` and `a__serve_remote` keep their guards for panics only: no
  cancellation reaches them, since `koo_cancel_point` answers no where the innermost
  guard is not one that stops.
- Holding off (step 6, S3) is `koo_cancel_point` answering no while the thread holds an
  actor it took inside the guard, and `given_up` answering no there too, so that waits
  in a local method are not cut. A local method runs with no deadline of its own. When
  it lets go of the actor (`__actor_put`), the check that follows delivers what was held
  off. There is no deadline swap to undo until Phase 1 gives tasks deadline stacks.
- The watcher, with its compare-and-swap on the serial (step 7). The server's thread
  publishes what it runs, seqlock style, when a handler's guard is entered and on every
  switch of place.
- A wait that finds its request given up answers as it timed out (`Waited::TimeUp`),
  having set the cancellation, and the compiler checks after every intrinsic that waits
  (`intrinsics::waits`), so the answer is never looked at. That is `Waited::Cancelled`
  without a new variant. A remote ask that is cancelled answers an empty constant, and
  closes its connection rather than keeping it.
- Request deadline and disconnect cancel the request (4.7), and so does the server's
  loop finding a waiting handler's client gone (`give_up`). The `STOPS` queue holds 4096
  statements instead of 64. `ASK_GRACE` and `MOST_CUT` are gone, and `cut_short` only
  asks `given_up`. Every program unwinds; there is no switch.
- A waiter for a pool connection that leaves because its request was given up wakes
  the next waiter, so a turn it may have been given is not lost. A function that calls
  a function value checks as it begins, as a recursive one does, since the value may be
  a way back into it.
- **Cost, as measured** (Apple Silicon, best of seven, against the last commit's
  compiler): nine of the README's eleven benchmarks are within 1.3%, and `errors` is
  14% faster. `collatz` is 5.6% slower and `sieve` 6.9%: each spends its time in a
  `while` loop of a few instructions, which cannot be cut into strips, so it pays the
  countdown on every pass. Those two miss §6's gate of 2%. Requests a second on the
  `bench/http` server are unchanged within noise.

**Spec:** S3, and S6's first passage (cancelled requests, with panics still jumping).

**Shows** (each marked *in the suite*, *by hand*, or *not shown*):
- **The spike in compiler output.** *In the suite* (`cancellation_unwinds`, on macOS
  arm64, Linux arm64 and Linux x86-64): a handler cancels itself in a loop three calls
  deep and six frames down a recursion, on a stack from `fiber::new_stack` and on the
  thread's, and the server ends with nothing allocated. *By hand*: the same built
  `--static` on Linux arm64 and x86-64, and with `--target linux-arm64` and
  `--target linux-x86-64` from macOS.
- **Every place a cancellation can be delivered.** *In the suite*: a sweep cancels one
  request after another at each check in turn, through a handler that does a little of
  everything, under `KOO_LEAKS` and, where the system has it, AddressSanitizer.
  Mutation controls, run against the suite: a personality that installs no pads leaks;
  a moved value passed from a slot the caller owns is dropped twice; glue left out of
  the analysis leaks. The compiler also stops with an internal error if a function the
  analysis calls unable to unwind makes a call that may.
- **Guards and the watcher.** *In the suite*: a cancelled handler is answered 503, not
  500. A watcher made to pause between what it reads and what it writes never cancels
  the next request in that place; mutation control, a plain store instead of the
  compare-and-swap, cancels it in 8 of 12 rounds (*by hand*).
- **Deadlines and disconnects.** *In the suite*: handlers that compute, recurse, sleep
  and wait on a remote ask are answered 503 at their deadline (within 10 ms plus at
  most 1024 passes of an inner loop); `pg_sleep(10)` is cut at its deadline and gone
  from `pg_stat_activity` within a second, where a database is given; a client that
  leaves frees the worker at once and is logged 499, for a handler computing or
  waiting. *By hand*: an `http.get` upstream sees its connection closed at the
  handler's deadline, 0.300 s after it was opened.
- **Local methods are never interrupted.** *In the suite*: a handler's deadline passes
  while a local actor method it asked runs; the method completes, the actor's state
  shows it, and then the handler unwinds to 503. Mutation control, no holding off:
  the method is interrupted, and the actor is left taken.
- **Pools.** *By hand*: a waiter whose client leaves while it waits for the only
  connection of a pool does not hold up the waiter behind it. *Not shown*: a waiter
  cancelled at the very moment it is given its turn; the turn is now passed on in that
  case, by reading.
- **Nothing leaks.** *By hand*: after 10,000 requests, 7,500 of them cut at their
  deadline, the process has as many descriptors open as before, and `KOO_LEAKS` is
  zero. *Not shown*: the same with pool connections in play.
- **The frozen-actor test** answers 503 at the deadline, without the extra second.
  *In the suite* (`a_handler_has_its_time`).
- **Cost.** Nine of the README's eleven benchmarks are within 1.3% and one is 14%
  faster; `collatz` (+5.6%) and `sieve` (+6.9%) miss the 2% gate. The `bench/http`
  server is unchanged. *Not shown*: `bench/actors`, and code growth.

### Phase 1: tasks

**Builds:**
- **`task.rs` in full** (4.1, 4.2):
  - the `Scheduler` per thread, moved out of `http.rs`, and `Task` for every task;
  - nested schedulers;
  - the growing tables, with the OS-thread count kept apart, and the 64-bit event tag;
  - the linked `Turns`, with its cross-thread wake;
  - `waits_elsewhere` for frozen outer schedulers;
  - freezing at task boundaries.
- **The guard machinery that any task needs** (4.3, step 5):
  - the scope guard's cancel and join on every exit, panic included;
  - the exit protocol;
  - boundaries named by causes, with outermost-wins;
  - working the cause out again at a guard;
  - the cleanup window's clamp (step 9).
- **The ask chain and the join edges of the wait graph** (S2, 4.6), so that a task
  started inside a method that asks the method's actor panics instead of hanging.
- **The trace record in the ask frame** (4.6), so that a remote method's
  `task.context().trace_id()` is its asker's.
- **The decisions of 4.8:** structural propagation, the owner as the first place of a
  nested scheduler, `task::landing()`, result slots and failure order. Its unwind
  attributes are already built in Phase 0.
- **`with_timeout`, `isolate`, `std/task` with `context()`, and the task bound.**
- **What Phase 0 left for tasks to bring** (see Phase 0's list): the `Task` record with
  its deadline stack, held floor and trace record, in place of the cancellation word in
  the thread block; the deadline swap of a local ask, and held floors inherited by the
  tasks started inside a held method (4.3 step 6); and stopping guards at `a__job` and
  `a__serve_remote`, which Phase 0 left with guards for panics only.

**Spec:** S1 except its §13.6 paragraph, S2 and S4. From S6: the side-by-side passage,
the cycle sentence, the indirect-call sentence, the 0.3 row of §13.7, and the "Settled
by tasks" entry without its `map_parallel` clause.

**Shows:**
- **`with_timeout`** works:
  - in `main`, both waiting and computing;
  - in a handler;
  - nested, where the outer wins and equal deadlines go to the outer.
- **Inside a held method:**
  - a `with_timeout` fires, and the asker's deadline does not reach the method;
  - `isolate` in X's method whose task asks X panics, naming X. Mutation control: no
    inherited chain, which makes the test hang until its time limit;
  - a request that disconnects while `isolate` runs inside a held method interrupts
    neither the method nor its task. Mutation control: no held floor.
- **`isolate`** turns a panic into `Panic` and lets cancellation through.
- **The task bound:** 300 tasks alive at once, more than today's 256 blocks, and the
  10,001st panics, naming the setting.
- **The context:** `task.context().remaining()` shrinks inside `with_timeout`.
- **Pools:** a task under a nested scheduler that needs a pool connection held by a
  parked handler gets one.
- **Overflow:** a task that recurses without end panics with "stack exhausted", and
  `isolate` turns that into `Panic`.
- **A deadline reaches the right boundary.** `with_timeout(200ms, () -> isolate(f))` in a
  handler, while `f` computes past 200 ms, fails with `Timeout`, and the handler answers
  on. It is not a 503. Mutation control: an upward write aimed at the owner's entry.
- **A cancellation the scope did not send goes up.** A request's only task left, in an
  `isolate`, is computing when the client disconnects, and the connection's readiness
  event has already been used. The request logs 499 and never reads the task's unwritten
  result. Mutation control: no write to the owner, after which the join's own check
  reports a fault.
- **Trace:** a remote method sees the asker's trace record in
  `task.context().trace_id()`.

### Phase 2: fan-out

**Builds:** `scope` and `spawn`, `all`, `race`, `map_parallel` and
`map_parallel_settled` (4.5). The §13.6 measurements of task spawn and switch, and of
memory per parked task, are published (Gate 2).

**Spec:** S5, S1's §13.6 paragraph, and the `map_parallel` clause of S6's entry.

**Shows:**
- **Section 1's handler:**
  - `all` of three upstreams of 100, 200 and 300 ms takes 300 ms ± 50, not 600;
  - `race` with a fast failure returns the slower success;
  - the losers' connections close within 100 ms of the winner.
- **Limits and failures:**
  - `map_parallel(limit: 8)` never has more than 8 in flight, which the upstream counts;
  - a failure cancels the siblings, and so does a panic in a task, which panics again in
    the owner;
  - a panic in a scope's own block joins the children first;
  - an early `return` from a scope's own block cancels, then joins.
- **A deadline reaches the right boundary.** `with_timeout(200ms, () -> all(a(), b()))`
  in a handler, while `a` computes past 200 ms, fails with `Timeout`, and the handler
  answers on, as Section 1's `! late: Timeout` arm does. Mutation control: an upward
  write aimed at the owner's entry.
- **A disconnect while one task computes and its sibling waits on a slow upstream.** The
  computing task unwinds and the cause goes up. The sibling's upstream sees its
  connection closed within 100 ms, and the request logs 499. Mutation control: no
  upward write.
- **An outer cause overtakes a nearer one.** A task of a scope sits inside a
  `with_timeout` whose deadline has just passed, and a sibling fails before that cause
  is delivered. The task must not run on past the `with_timeout`. Mutation control:
  "the first cause wins".
- **Elsewhere:** the same tests in `main` and in a supervisor-side actor method, and a
  scope's task inside X's method that asks X panics, naming X.
- **Remote actors:**
  - three tasks of one handler ask one remote actor at once, and are served one at a
    time;
  - a cancelled queued ask is never processed, as the actor's count shows;
  - S2's crossed cycle panics in the supervisor.
- **Failure order:** a task fails, and then the scope's own block reaches `fail` before
  a cancellation point. The scope reports the task's error. A `race` loser that finishes
  late leaves `KOO_LEAKS` at zero.
- **On Control Plane (`koolang`):** 1,000 hedged requests a second for 10 minutes, with
  flat memory and descriptors.

## 6. Measures that gate a merge

- **Leaks:** `KOO_LEAKS` is zero after every cancellation test.
- **Descriptors and pools:** a server's descriptors, and its pools' connections, return
  to their starting counts after each cancellation load test, on Linux and macOS.
- **Speed:** no benchmark in the README slows by more than 2% (§13.6's "Under 2 percent
  combined").
- **Code size:** binary growth is reported. More than 10% for hello or the orders example
  needs a reason in the pull request.
- **Determinism:** timing tests assert an order or a bound with a margin, never an exact
  time.

## 7. Documentation

- **SPEC:** S1 to S6, each with the phase that makes it true (Section 5).
- **The book:**
  - a new Chapter 12, "Tasks", with generated outputs: `all`, `race`, `with_timeout`,
    `isolate`, `scope` and `map_parallel`, cancellation, and the one-thread rule and what
    it costs;
  - Chapter 10, the request deadline as cancellation (4.7);
  - §9.11, a fan-out inside a local method, and S3;
  - Appendices A and B.
- **README and tour:** "Not yet" loses tasks and gains the limits of 4.2.
- **The proposal itself** stays in `docs/proposals/`, because `docs/book/` is run by the
  test suite and this file's examples cannot run until Phase 2.

## 8. Risks

| Risk | Answer |
| --- | --- |
| Unwinding fails in compiler output on a target | The spike's shape, with the shipped personality and a task's kind of stack, already works on all of them. Phase 0 checks the compiler's own output first. Fallback: the hidden flag (4.3) |
| Pads slow code or grow it | Pads only where the bit is set, and shared by scope. The 2% and 10% gates |
| A task's 8 MiB of address space | Only touched pages are memory. The task bound limits the count. Stacks are reused |
| A handler's children starve its worker by computing | As a computing handler does today. Stated in the book. Lifted by the threads proposal |
| Closing a pg connection does not stop a running statement | CancelRequest first, through the stopper that exists |
| `longjmp` panics and unwinding together | Both stop at the same guards, which restore the same state. Panics skip pads exactly as they skip frames today |

## 9. Follow-ups, each its own proposal

- Panics through the pads.
- Tasks across threads, with §7.1's fairness.
- `Channel` and `select`.
- `spawn` directly in actor methods.
- `koo.toml`'s `runtime.*` keys.
- Streamed bodies; a TCP listener.
- Trace propagation to other servers and databases (`std/trace`, milestone 0.6).

## 10. Order of work

Phases 0, 1 and 2, in that order, each merged before the next begins.

## 11. The earlier draft, point by point

| Earlier draft | Here |
| --- | --- |
| scope, spawn, all, with_timeout; context inherited; scopes join | Phases 1 and 2, with `race`, `map_parallel` and `isolate`, which the goal needs |
| HTTP, SQL and TCP waits honor cancellation within the cleanup window | 4.4 says what each does to its connection; 4.3, step 9, covers the window |
| Concurrent actor asks with bounded mailboxes, cycle detection, one method at a time | 4.6, Phases 1 and 2. The spec's cycle rule is fixed (S2) |
| "Cancellation ... signals running handlers at cancellation points" | Not done: §7.7 says a begun method is never interrupted. S3 covers the local case |
| A new first-success combinator | Not needed: §7.2's `race` already returns the first success |
| Channels, select, streaming bodies, a TCP listener | Section 9, separate proposals |
| Ship scoped asks before an async-ask handle | Kept. §7.8 has no futures, and this adds none |
