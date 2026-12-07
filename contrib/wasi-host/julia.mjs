// The Julia runtime's side of the host (src/wasm-host.h): the import
// task_switch and the exports task_entry and interrupt. The libuv side (wait,
// wake, io) is uv.mjs.
//
// A task runs on an *execution*, one call of the export task_entry, which the
// runtime names by the address of its record. task_switch(self, next, start)
// suspends the calling execution as `self` and continues `next`: as a new
// execution entering task_entry(next) if `start`, else by resuming it. With
// `self` 0 the calling execution has ended and returns at once. The runtime
// pools executions itself; the host only starts and resumes them.

const isNull = (x) => x === 0 || x === 0n;

// Returns { imports, attach(instance) }: `imports` go into the host import
// module, and `attach` is called with the instance before it runs. `fail` is
// called with what an execution other than the entry threw (an ExitStatus
// when the module exits from a task).
export function juliaHost({ fail }) {
  const suspended = new Map();
  let switches = 0, executions = 0;
  let entry = null;
  let instance = null;

  const start = (next) => {
    entry ??= WebAssembly.promising(instance.exports.task_entry);
    entry(next).catch(fail);
  };

  function taskSwitch(self, next, start_) {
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
    return new Promise((resolve) => suspended.set(self, resolve));
  }

  const onSigint = () => instance.exports.interrupt();

  return {
    imports: { task_switch: new WebAssembly.Suspending(taskSwitch) },
    attach(inst) {
      instance = inst;
      // Ctrl-C reaches the host as SIGINT only while the terminal is not raw;
      // in raw mode it is input, which the module reads itself.
      if (typeof instance.exports.interrupt === 'function') process.on('SIGINT', onSigint);
    },
    // task switches, executions started, executions suspended now
    stats: () => ({ switches, executions, suspended: suspended.size }),
    detach() {
      process.off('SIGINT', onSigint);
    },
  };
}
