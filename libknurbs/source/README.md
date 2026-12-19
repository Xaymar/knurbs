# libknurbs/source

Notes on the implementation that do not belong in the public headers.

## Graph executor: locks

Files: `graph/executor.cpp`, `executor-impl.hpp`, `instance-holder.*`, `instance-store.*`, `dispatch.hpp`.

Rule: no lock below is held while plugin code runs (`node_type`/`node_instance` calls, destructors of payloads, the
`recompile_needed` callback). Every call into an instance goes through `dispatch()` after `enter_instance()`, with no
lock held; anything that could drop the last reference to a payload, instance or state is collected (`garbage`,
`dropped`, `retired`) and released after the lock. Objects that hold instances or payloads (`prepared_plan`,
`instance_holder`) are deleted on the core's destruction queue (inline once it is stopped), so releasing a reference
under a lock never runs their destructors there, except after the queue has stopped; the lock holders below keep other
references until after the unlock for that reason.

Order, outermost first. A lock may only be taken while holding locks of an earlier line.

| Level | Lock | Guards | Taken while holding |
| ----- | ---- | ------ | ------------------- |
| 1 | `plan_lock_` | `set_plan` serialisation, `plan_seq_`; held across `prepare()` | `mutex_`, `node_runtime::lock`, `instance_holder::lock_` |
| 2 | `mutex_` (executor) | `current_`, `states_`, every node's `cache` and `captures` and `done` waits, `captured_for` | `node_runtime::lock` (`set_plan`, `timings`), `instance_holder::lock_` (`set_plan`) |
| 3 | `node_runtime::lock` | counters and timings, `failed`/`failure`, settings and result generations, `users`, `last_active` | `instance_holder::lock_` (`claim_idle`) |
| 4 | `instance_holder::lock_` | the lifecycle state, `in_flight_`, `processing_`, the applied settings, retirement | nothing |

Leaf locks (nothing else is taken while they are held, and they are never held together with one another):
`pool_lock_` (worker queue, tasks, `stopping_`, recompile counters, worker bookkeeping, and `workers_`: `stop()` takes
the workers out under it and joins them with no lock held, so it needs no lock of its own), `level_job::lock` (completion
count and error of one level), `instance_store_impl::mutex_` (`entries_`), and the core task queue's own lock.

Details:

- `tick()` takes `mutex_` for short sections only: to read `current_`, and in `evaluate()` to claim, wait for
  (`node_runtime::done`, a condition variable on `mutex_`, so waiting releases it) or finish a cache entry. Plugin calls,
  `plan_activity()`, `enter_instance()` and the `level_job` run between those sections with nothing held.
  `node_runtime::enter/leave` and `fail()`/`is_failed()` take only the state's lock.
- `set_plan()`: `plan_lock_`, then `prepare()` (which takes `mutex_` alone to create states, then the state lock for
  `settle`/`result_generation`, and the holder lock for `clear_failure`), then `plan_lock_` + `mutex_` to swap
  `current_` and mark holders current or retired (`set_current`, which takes the holder lock). The instances that need
  `retire()` are collected and retired after both locks are gone; `old` is released then too.
- `instance_holder`: `begin`, `end`, `finish_*`, `claim_idle`, `set_current`, `mark_failed` and `clear_failure` hold `lock_` only
  for state changes; `activate`, `update` and `deactivate` run between `begin()`/`claim_idle()` and `finish_*()` with
  `lock_` released, the `life_` state (`activating`, `updating`, `deactivating`) excludes other callers. `retire()`
  posts to the destruction queue (or runs inline once it is stopped) after `lock_` is gone.
- `deactivate_idle()` uses `node_runtime::claim_idle`, which holds the state lock while it claims the holder, so that
  `enter()` cannot slip in between; `deactivate()` itself runs after both are released.
- The worker pool: `run_level()` pushes jobs under `pool_lock_` and then works on the job itself. Workers take jobs
  and tasks under `pool_lock_` and run them outside it. `request_recompile()` queues a task under `pool_lock_`;
  `recompile_needed` runs on a worker with no lock held.
- `instance_store::acquire` calls `node_type::create` outside `mutex_`; replaced entries and those dropped by
  `retain_only` are released after the lock.
- Waiting: besides `done`, a thread waits on `instance_holder::changed_` (a transition, an update or another
  `process()` of the instance in flight) and
  `level_job::finished`. None of these waits is entered with another lock held (the holder wait holds only `lock_`).
