# The generic builtins usable at both WASI widths exclude host facilities and unsupported floating-point types.
excluded := enable_execute_stack clear_cache emutls gcc_personality_v0 eprintf os_version_check \
	trampoline_setup cpu_model fp_mode aarch64 apple_versioning atomic_flag_clear \
	atomic_flag_clear_explicit atomic_flag_test_and_set atomic_flag_test_and_set_explicit \
	atomic_signal_fence atomic_thread_fence truncdfbf2 truncsfbf2 extendbfsf2 divxc3 mulxc3 crtbegin crtend \
	floatdixf floatundixf fixxfdi fixxfti fixunsxfdi fixunsxfsi fixunsxfti floattixf \
	floatuntixf powixf2 extendhfxf2 truncxfhf2 extendxftf2 trunctfxf2
sources := $(filter-out $(addprefix $(source)/,$(addsuffix .c,$(excluded))),$(wildcard $(source)/*.c))
objects := $(patsubst $(source)/%.c,$(build)/%.o,$(sources))

.DELETE_ON_ERROR:
$(archive): $(objects)
	$(AR) rcs "$@" $^

$(build)/%.o: $(source)/%.c | $(build)
	$(CC) --target=$(target) --sysroot="$(sysroot)" -resource-dir="$(resource)" -O2 -fno-builtin -fvisibility=hidden \
		-DVISIBILITY_HIDDEN -std=c11 $(prefix_map) -ffile-prefix-map="$(source)"=compiler-rt/lib/builtins -c "$<" -o "$@"

$(build):
	mkdir -p "$@"
