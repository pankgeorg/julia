// This file is a part of Julia. License is MIT: https://julialang.org/license

export default function rejectInstallation(mode) {
  // The command itself is already compiled and waiting for input.
  if (mode === 'csp') {
    document.addEventListener('securitypolicyviolation', ({ blockedURI }) => {
      if (blockedURI === 'wasm-eval') console.info('CSP refused the generated WebAssembly module');
    });
    const meta = document.createElement('meta');
    meta.httpEquiv = 'Content-Security-Policy';
    meta.content = "script-src 'self'";
    document.head.append(meta);
  } else {
    WebAssembly.Module = new Proxy(WebAssembly.Module, {
      construct() { throw new WebAssembly.CompileError('test engine refused the generated module'); },
    });
  }
}
