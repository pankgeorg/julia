/* Included before each of libuv's tests. WASI preview1 is POSIX-like but
 * defines none of the macros the tests look for, has no user ids (the tests
 * run as a user that is not root) and has no threads to signal. */
#define __POSIX__ 1
#define getuid() 1000
#define geteuid() 1000
#define getgid() 1000
#define getegid() 1000
#define pthread_kill(thread, sig) ((void) (thread), (void) (sig), -1)
/* The wasm64 C library does not declare pipe(); libuv-runner.c defines it
 * where the C library does not (it fails: preview1 cannot make pipes). */
int pipe(int fds[2]);
