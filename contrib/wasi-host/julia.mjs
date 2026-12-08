// The Julia runtime's side of the host (src/wasm-host.h): the import
// task_switch and the export task_entry. The libuv side (wait, wake, io) is
// uv.mjs; run.mjs delivers interrupts through the export interrupt.
//
// A task runs on an *execution*, one call of the export task_entry, which the
// runtime names by the address of its record. task_switch(self, next, start)
// suspends the calling execution as `self` and continues `next`: as a new
// execution entering task_entry(next) if `start`, else by resuming it. With
// `self` 0 the calling execution has ended and returns at once. The runtime
// pools executions itself; the host only starts and resumes them.
//
// An execution that ends because the engine's stack was exhausted has had its
// frames unwound without the runtime's handlers. If the module exports
// task_overflow, the host enters it, as a new execution under the same name,
// to end that task with StackOverflowError; otherwise it fails. The root
// task's execution is the module's entry (run.mjs).
//
// Once disposed, nothing is started or resumed: every suspended execution
// stays suspended, and is released with what holds it.

const isNull = (x) => x === 0 || x === 0n;
const never = () => new Promise(() => {});

// The engine's stack overflow, as V8 and JavaScriptCore (RangeError) and
// SpiderMonkey (InternalError) report it.
export const isStackExhaustion = (e) =>
  (e instanceof RangeError && /call stack/i.test(e.message)) ||
  (e?.name === 'InternalError' && /recursion/i.test(e.message));

// Returns { imports, attach(instance, module, moduleName), stats(), dispose() }:
// `imports` go into the host import module, and `attach` is called with the
// instance before it runs; it throws if the module imports task_switch (from
// `moduleName`) but exports no task_entry. `fail` is called with what an
// execution other than the entry threw (an ExitStatus when the module exits
// from a task), or with the error starting one.
export function juliaHost({ fail }) {
  let suspended = new Map();
  let switches = 0, executions = 0;
  let entry = null, overflow = null;
  let instance = null;
  let closed = false;
  let overflows = 0;

  const start = (next, overflowed = false) => {
    if (closed) return;
    let run;
    try {
      if (overflowed) {
        overflows++;
        overflow ??= WebAssembly.promising(instance.exports.task_overflow);
        run = overflow(next);
      } else {
        entry ??= WebAssembly.promising(instance.exports.task_entry);
        run = entry(next);
      }
    } catch (e) {
      fail(e);
      return;
    }
    run.catch((e) => {
      if (closed) return;
      if (isStackExhaustion(e) && typeof instance.exports.task_overflow === 'function') start(next, true);
      else fail(e);
    });
  };

  function taskSwitch(self, next, start_) {
    if (closed) return never();
    switches++;
    if (start_) {
      executions++;
      // the new execution starts once the calling one has suspended
      queueMicrotask(() => start(next));
    } else {
      const resume = suspended.get(next);
      if (resume === undefined) throw new Error(`task_switch: execution ${next} is not suspended`);
      suspended.delete(next);
      resume();
    }
    if (isNull(self)) return undefined;
    return new Promise((resolve) => suspended.set(self, resolve))
      .then((v) => (closed ? never() : v));
  }

  return {
    imports: { task_switch: new WebAssembly.Suspending(taskSwitch) },
    attach(inst, module = null, moduleName = null) {
      instance = inst;
      if (module === null || moduleName === null) return;
      const imported = WebAssembly.Module.imports(module)
        .some((i) => i.module === moduleName && i.name === 'task_switch');
      if (imported && typeof inst.exports.task_entry !== 'function')
        throw new Error('the module imports task_switch but exports no task_entry');
    },
    // task switches, executions started, executions suspended now
    stats: () => ({ switches, executions, suspended: suspended.size, overflows }),
    dispose() {
      closed = true;
      suspended = new Map();
    },
  };
}
