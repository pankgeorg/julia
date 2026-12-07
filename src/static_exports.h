// This file is a part of Julia. License is MIT: https://julialang.org/license

// Prototypes of the public runtime functions (jl_exported_funcs.inc) that no
// other header declares, for code that takes the address of every one of them.
// Each must match its definition exactly: on targets that check signatures at
// link time, a mismatched declaration does not resolve to the definition.

#ifndef JL_STATIC_EXPORTS_H
#define JL_STATIC_EXPORTS_H

#include "julia.h"
#include "julia_internal.h"
#include "processor.h"

#ifdef __cplusplus
extern "C" {
#endif

struct addrinfo;

JL_DLLEXPORT jl_gcframe_t **jl_autoinit_and_adopt_thread(void) JL_CANSAFEPOINT_ENTER;
JL_DLLEXPORT jl_module_t *jl_begin_new_module(jl_module_t *parent_module, jl_sym_t *name, int std_imports, const char *filename, int lineno) JL_CANSAFEPOINT;
JL_DLLEXPORT uint8_t jl_cache_flags(void);
JL_DLLEXPORT jl_value_t *jl_call_in_typeinf_world(jl_value_t **args, int nargs) JL_CANSAFEPOINT;
JL_DLLEXPORT void *jl_calloc(size_t nm, size_t sz) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_check_pkgimage_clones(char *data);
JL_DLLEXPORT void jl_clear_implicit_imports(jl_module_t *m) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_debug_method_invalidation(int state) JL_CANSAFEPOINT;
JL_DLLEXPORT void jl_deprecate_binding(jl_module_t *m, jl_sym_t *var, int flag) JL_CANSAFEPOINT;
JL_DLLEXPORT void jl_dump_host_cpu(void);
JL_DLLEXPORT void jl_end_new_module(jl_module_t *newm) JL_CANSAFEPOINT;
JL_DLLEXPORT void jl_exit_on_sigint(int on);
JL_DLLEXPORT void jl_gc_add_finalizer_th(jl_ptls_t ptls, jl_value_t *v, jl_value_t *f) JL_NOTSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_gc_allocobj(size_t sz) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_taggedvalue_t *jl_gc_find_taggedvalue_pool(char *p, size_t *osize_p);
JL_DLLEXPORT jl_value_t *jl_get_cpu_features(void);
JL_DLLEXPORT jl_value_t *jl_get_cpu_name(void);
JL_DLLEXPORT jl_value_t *jl_get_excstack(jl_task_t* task, int include_bt, int max_entries) JL_CANSAFEPOINT;
JL_DLLEXPORT void jl_get_fenv_consts(int *ret);
JL_DLLEXPORT jl_value_t *jl_get_image_file(void) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_get_JIT(void) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_get_julia_bin(void) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_get_julia_bindir(void) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_module_t *jl_get_module_of_binding(jl_module_t *m, jl_sym_t *var) JL_CANSAFEPOINT;
JL_DLLEXPORT int jl_getnameinfo(uv_loop_t *loop, uv_getnameinfo_t *req, void *host, uint16_t port, int flags, uv_getnameinfo_cb uvcb, int ipv6);
JL_DLLEXPORT jl_task_t *jl_get_next_task(void) JL_NOTSAFEPOINT;
JL_DLLEXPORT int8_t jl_get_task_threadpoolid(jl_task_t *t);
JL_DLLEXPORT int16_t jl_get_task_tid(jl_task_t *t) JL_NOTSAFEPOINT;
JL_DLLEXPORT int jl_has_so_reuseport(void);
JL_DLLEXPORT void jl_init_restored_module(jl_value_t *mod) JL_CANSAFEPOINT;
JL_DLLEXPORT void jl_init_with_image(const char *julia_bindir, const char *image_path) JL_CANSAFEPOINT_ENTER;
JL_DLLEXPORT jl_value_t *jl_intersect_types(jl_value_t *x, jl_value_t *y) JL_CANSAFEPOINT;
JL_DLLEXPORT int jl_in_threaded_region(void);
JL_DLLEXPORT void jl_iolock_begin(void) JL_CANSAFEPOINT;
JL_DLLEXPORT void jl_iolock_end(void) JL_CANSAFEPOINT;
JL_DLLEXPORT int jl_ios_buffer_n(ios_t *s, const size_t n);
JL_DLLEXPORT long jl_ios_fd(ios_t *s);
JL_DLLEXPORT uint64_t jl_ios_get_nbyte_int(ios_t *s, const size_t n);
JL_DLLEXPORT int8_t jl_is_assertsbuild(void) JL_NOTSAFEPOINT;
JL_DLLEXPORT int jl_is_binding_deprecated(jl_module_t *m, jl_sym_t *var) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_is_char_signed(void);
JL_DLLEXPORT int jl_is_compilable(jl_tupletype_t *types) JL_CANSAFEPOINT;
JL_DLLEXPORT int jl_is_identifier(const char *str) JL_NOTSAFEPOINT;
JL_DLLEXPORT int8_t jl_is_in_pure_context(void);
JL_DLLEXPORT int8_t jl_is_memdebug(void) JL_NOTSAFEPOINT;
JL_DLLEXPORT int jl_is_task_started(jl_task_t *t) JL_NOTSAFEPOINT;
JL_DLLEXPORT uint8_t jl_istopmod(jl_module_t *mod);
JL_DLLEXPORT jl_value_t *jl_load_(jl_module_t *module, jl_value_t *filename) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_lookup_code_address(void *ip, int skipC) JL_CANSAFEPOINT;
JL_DLLEXPORT int64_t jl_lseek(int fd, int64_t offset, int whence);
JL_DLLEXPORT int32_t jl_lstat(const char *path, char *statbuf);
JL_DLLEXPORT jl_value_t *jl_macroexpand(jl_value_t *expr, jl_module_t *inmodule, int recursive, int inplace, int expand_scope) JL_CANSAFEPOINT;
JL_DLLEXPORT void *jl_malloc(size_t sz) JL_CANSAFEPOINT;
JL_DLLEXPORT uint8_t jl_match_cache_flags(uint8_t requested_flags, uint8_t actual_flags);
JL_DLLEXPORT uint8_t jl_match_cache_flags_current(uint8_t flags);
JL_DLLEXPORT void jl_membarrier(void);
JL_DLLEXPORT void jl_method_table_disable(jl_method_t *method) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_uuid_t jl_module_build_id(jl_module_t *m);
JL_DLLEXPORT jl_sym_t *jl_module_getloc(jl_module_t *m, int32_t *line);
JL_DLLEXPORT jl_value_t *jl_module_names(jl_module_t *m, int all, int imported, int usings, size_t world) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_module_t *jl_module_parent(jl_module_t *m);
JL_DLLEXPORT int jl_module_public_p(jl_module_t *m, jl_sym_t *var) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_module_usings(jl_module_t *m) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_uuid_t jl_module_uuid(jl_module_t* m);
JL_DLLEXPORT void jl_native_alignment(uint_t *int8align, uint_t *int16align, uint_t *int32align, uint_t *int64align, uint_t *float32align, uint_t *float64align);
JL_DLLEXPORT int32_t jl_nb_available(ios_t *s);
JL_DLLEXPORT jl_opaque_closure_t *jl_new_opaque_closure_from_code_info(jl_tupletype_t *argt, jl_value_t *rt_lb, jl_value_t *rt_ub, jl_module_t *mod, jl_code_info_t *ci, int lineno, jl_value_t *file, int nargs, int isva, jl_value_t *env, int do_compile, int isinferred) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_opaque_closure_t *jl_new_opaque_closure_from_code_info_in_world(jl_tupletype_t *argt, jl_value_t *rt_lb, jl_value_t *rt_ub, jl_module_t *mod, jl_code_info_t *ci, int lineno, jl_value_t *file, int nargs, int isva, jl_value_t *env, int do_compile, int isinferred, size_t world) JL_CANSAFEPOINT;
JL_DLLEXPORT struct addrinfo *jl_next_from_addrinfo(struct addrinfo *addrinfo);
JL_DLLEXPORT jl_value_t *jl_normalize_to_compilable_sig(jl_tupletype_t *ti, jl_svec_t *env, jl_method_t *m, int return_if_compileable) JL_CANSAFEPOINT;
JL_DLLEXPORT int jl_obvious_subtype(jl_value_t *x, jl_value_t *y, int *subtype);
JL_DLLEXPORT jl_value_t *jl_prepend_cwd(jl_value_t *str) JL_CANSAFEPOINT;
JL_DLLEXPORT void jl_profile_clear_data(void);
JL_DLLEXPORT uint64_t jl_profile_delay_nsec(void);
JL_DLLEXPORT uint8_t *jl_profile_get_data(void);
JL_DLLEXPORT int jl_profile_init(size_t maxsize, uint64_t delay_nsec);
JL_DLLEXPORT int jl_profile_is_running(void);
JL_DLLEXPORT size_t jl_profile_len_data(void);
JL_DLLEXPORT size_t jl_profile_maxlen_data(void);
JL_DLLEXPORT int jl_profile_start_timer(uint8_t all_tasks);
JL_DLLEXPORT void jl_profile_stop_timer(void);
JL_DLLEXPORT int jl_queue_work(void (*work_func)(void *), void *work_ctx, void (*notify_func)(void *, void *), void *notify_data1, void *notify_data2) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_readuntil(ios_t *s, uint8_t delim, uint8_t str, uint8_t chomp) JL_CANSAFEPOINT;
JL_DLLEXPORT int jl_read_verify_header(ios_t *s, uint32_t *flags, uint32_t *checksum, int64_t *dataendpos, int64_t *datastartpos) JL_CANSAFEPOINT;
JL_DLLEXPORT void *jl_realloc(void *p, size_t sz) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_restore_package_image_from_file(const char *fname, jl_array_t *depmods, int completeinfo, const char *pkgname, int ignore_native) JL_CANSAFEPOINT;
JL_DLLEXPORT int jl_running_on_valgrind(void);
JL_DLLEXPORT long jl_SC_CLK_TCK(void);
JL_DLLEXPORT void jl_set_istopmod(jl_module_t *self, uint8_t isprimary);
JL_DLLEXPORT void jl_set_module_uuid(jl_module_t *m, jl_uuid_t uuid);
JL_DLLEXPORT void jl_set_typeinf_func(jl_value_t *f) JL_CANSAFEPOINT;
JL_DLLEXPORT int jl_signal_is_reserved(int sig);
JL_DLLEXPORT const char *jl_signal_name(int sig);
JL_DLLEXPORT int jl_signal_take_pending(void);
JL_DLLEXPORT int jl_signal_watch_start(int sig, int intercept, uv_async_cb cb);
JL_DLLEXPORT void jl_signal_watch_stop(int sig, int intercept);
JL_DLLEXPORT int jl_sigrtmax(void);
JL_DLLEXPORT int jl_sigrtmin(void);
JL_DLLEXPORT int jl_spawn(char *name, char **argv, uv_loop_t *loop, uv_process_t *proc, uv_stdio_container_t *stdio, int nstdio, uint32_t flags, char **env, char *cwd, char* cpumask, size_t cpumask_size, uint32_t uid, uint32_t gid, uv_exit_cb cb) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_specializations_lookup(jl_method_t *m, jl_value_t *type) JL_CANSAFEPOINT;
JL_DLLEXPORT void jl_switch(void) JL_CANSAFEPOINT_ENTER_LEAVE;
JL_DLLEXPORT jl_task_t *jl_task_get_next(jl_value_t *trypoptask, jl_value_t *q, jl_value_t *checkempty) JL_CANSAFEPOINT;
JL_DLLEXPORT void jl_throw_out_of_memory_error(void);
JL_DLLEXPORT jl_nullable_float64_t jl_try_substrtod(char *str, size_t offset, size_t len);
JL_DLLEXPORT jl_nullable_float32_t jl_try_substrtof(char *str, size_t offset, size_t len);
JL_DLLEXPORT int jl_tty_set_mode(uv_tty_t *handle, int mode);
JL_DLLEXPORT jl_svec_t *jl_type_intersection_with_env(jl_value_t *a, jl_value_t *b) JL_CANSAFEPOINT;
JL_DLLEXPORT uint32_t jl_crc32c_sw(uint32_t crc, const char *buf, size_t len);
JL_DLLEXPORT jl_value_t *jl_gf_invoke_lookup(jl_value_t *types, jl_value_t *mt, size_t world) JL_CANSAFEPOINT;
JL_DLLEXPORT jl_value_t *jl_ceil_llvm_withtype(jl_value_t *ty, jl_value_t *a) JL_CANSAFEPOINT;

#ifdef __cplusplus
}
#endif

#endif
