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
// Once disposed, nothing is started or resumed: every suspended execution
// stays suspended, and is released with what holds it.

const isNull = (x) => x === 0 || x === 0n;
const never = () => new Promise(() => {});

// Returns { imports, attach(instance, module, moduleName), stats(), dispose() }:
// `imports` go into the host import module, and `attach` is called with the
// instance before it runs; it throws if the module imports task_switch (from
// `moduleName`) but exports no task_entry. `fail` is called with what an
// execution other than the entry threw (an ExitStatus when the module exits
// from a task), or with the error starting one.
export function juliaHost({ fail }) {
  let suspended = new Map();
  let switches = 0, executions = 0;
  let entry = null;
  let instance = null;
  let closed = false;

  const start = (next) => {
    if (closed) return;
    let run;
    try {
      entry ??= WebAssembly.promising(instance.exports.task_entry);
      run = entry(next);
    } catch (e) {
      fail(e);
      return;
    }
    run.catch((e) => { if (!closed) fail(e); });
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
    stats: () => ({ switches, executions, suspended: suspended.size }),
    dispose() {
      closed = true;
      suspended = new Map();
    },
  };
}
