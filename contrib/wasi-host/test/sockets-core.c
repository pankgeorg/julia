// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "check.h"
#include "julia.h"

void jl_init_(jl_image_buf_t);
void libsupport_init(void);
void jl_switchto(jl_task_t **);
void jl_wasm_set_root_suspendable(int);

void *jl_image_pointers[6];
void *jl_image_unpack;
uint32_t jl_system_image_checksum;
const char jl_system_image_data[1];
size_t jl_system_image_size;

static uv_loop_t *loop;
static uv_tcp_t server, peer, client;
static uv_connect_t connection;
static uv_write_t write_request;
static uv_process_t child;
static struct sockaddr_in address;
static int accepted, sent, got_byte;
static char byte;

static void alloc_byte(uv_handle_t *stream, size_t size, uv_buf_t *buf)
{
    *buf = uv_buf_init(&byte, 1);
}

static void read_byte(uv_stream_t *stream, ssize_t n, const uv_buf_t *buf)
{
    CHECK(n >= 0);
    if (n == 1) {
        got_byte = 1;
        CHECK_EQ(uv_read_stop(stream), 0);
    }
}

static void written(uv_write_t *req, int status)
{
    CHECK_EQ(status, 0);
    sent = 1;
}

static void send_byte(uv_stream_t *stream, char data)
{
    uv_buf_t buf = uv_buf_init(&data, 1);
    sent = 0;
    CHECK_EQ(uv_write(&write_request, stream, &buf, 1, written), 0);
    while (!sent)
        uv_run(loop, UV_RUN_ONCE);
}

static char receive_byte(uv_stream_t *stream)
{
    got_byte = 0;
    CHECK_EQ(uv_read_start(stream, alloc_byte, read_byte), 0);
    while (!got_byte)
        uv_run(loop, UV_RUN_ONCE);
    return byte;
}

static void accept_peer(uv_stream_t *listener, int status)
{
    CHECK_EQ(status, 0);
    CHECK_EQ(uv_tcp_init(loop, &peer), 0);
    CHECK_EQ(uv_accept(listener, (uv_stream_t *)&peer), 0);
    accepted = 1;
}

static void start_server(void)
{
    int len = sizeof(address);
    accepted = 0;
    CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &address), 0);
    CHECK_EQ(uv_tcp_init(loop, &server), 0);
    CHECK_EQ(uv_tcp_bind(&server, (struct sockaddr *)&address, 0), 0);
    CHECK_EQ(uv_listen((uv_stream_t *)&server, 1, accept_peer), 0);
    CHECK_EQ(uv_tcp_getsockname(&server, (struct sockaddr *)&address, &len), 0);
}

static void serve_echo(void)
{
    while (!accepted)
        uv_run(loop, UV_RUN_ONCE);
    char request = receive_byte((uv_stream_t *)&peer);
    send_byte((uv_stream_t *)&peer, request);
    uv_close((uv_handle_t *)&peer, NULL);
    uv_close((uv_handle_t *)&server, NULL);
}

static void connected(uv_connect_t *req, int status)
{
    CHECK_EQ(status, 0);
    *(int *)req->data = 1;
}

static void connect_client(void)
{
    int done = 0;
    connection.data = &done;
    CHECK_EQ(uv_tcp_init(loop, &client), 0);
    CHECK_EQ(uv_tcp_connect(&connection, &client, (struct sockaddr *)&address, connected), 0);
    while (!done)
        uv_run(loop, UV_RUN_ONCE);
}

static void check_reply(void)
{
    CHECK_EQ(receive_byte((uv_stream_t *)&client), 'J');
    uv_close((uv_handle_t *)&client, NULL);
}

static void child_exit(uv_process_t *proc, int64_t status, int signal)
{
    CHECK_EQ(status, 0);
    CHECK_EQ(signal, 0);
    uv_close((uv_handle_t *)proc, NULL);
}

static void set_pointer(const char *name, void *pointer)
{
    jl_set_const(jl_main_module, jl_symbol(name), jl_box_voidpointer(pointer));
}

static void check_exception(jl_task_t *task)
{
    if (task->_isexception) {
        jl_static_show(JL_STDERR, task->result);
        fputc('\n', stderr);
        exit(1);
    }
}

static jl_value_t *evaluate(const char *source)
{
    jl_value_t *value = jl_eval_string(source);
    if (!value) {
        jl_static_show(JL_STDERR, jl_exception_occurred());
        exit(1);
    }
    return value;
}

static void check_tasks(void)
{
    start_server();
    connect_client();
    while (!accepted)
        uv_run(loop, UV_RUN_ONCE);
    char request = 'J', reply;
    uv_buf_t out = uv_buf_init(&request, 1);
    uv_buf_t back = uv_buf_init(&reply, 1);
    set_pointer("probe_client", &client);
    set_pointer("probe_peer", &peer);
    set_pointer("probe_out", &out);
    set_pointer("probe_back", &back);
    jl_set_const(jl_main_module, jl_symbol("probe_one"), jl_box_uint32(1));
    jl_set_const(jl_main_module, jl_symbol("root_task"), (jl_value_t *)jl_current_task);
    evaluate("function return_to_root()\n"
             "    ccall(:jl_set_next_task, Core.Nothing, (Core.Any,), root_task)\n"
             "    ccall(:jl_switch, Core.Nothing, ())\n"
             "end");
    jl_value_t *hook = evaluate("done(t) = (ccall(:jl_sigatomic_end, Core.Nothing, ()); return_to_root())");
    jl_base_module = jl_new_module(jl_symbol("ProbeBase"), jl_main_module);
    jl_set_const(jl_base_module, jl_symbol("task_done_hook"), hook);
    evaluate("send_byte(stream, buf) = ccall(:uv_try_write, Core.Int32, "
             "(Core.Ptr{Core.Nothing}, Core.Ptr{Core.Nothing}, Core.UInt32), stream, buf, probe_one)");
    evaluate("serve() = send_byte(probe_peer, probe_back)");
    evaluate("request() = send_byte(probe_client, probe_out)");
    jl_current_task->world_age = jl_get_world_counter();

    jl_task_t *a = NULL, *b = NULL;
    JL_GC_PUSH2(&a, &b);
    a = jl_new_task(jl_get_global(jl_main_module, jl_symbol("serve")), jl_nothing, 0);
    b = jl_new_task(jl_get_global(jl_main_module, jl_symbol("request")), jl_nothing, 0);
    jl_switchto(&b);
    check_exception(b);
    CHECK_EQ(jl_unbox_int32(b->result), 1);
    reply = receive_byte((uv_stream_t *)&peer);
    jl_switchto(&a);
    check_exception(a);
    CHECK_EQ(jl_unbox_int32(a->result), 1);
    CHECK_EQ(a->_state, JL_TASK_STATE_DONE);
    CHECK_EQ(b->_state, JL_TASK_STATE_DONE);
    check_reply();
    uv_close((uv_handle_t *)&peer, NULL);
    uv_close((uv_handle_t *)&server, NULL);
    CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
    JL_GC_POP();
}

int main(int argc, char **argv)
{
    test_init();
    libsupport_init();
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
    jl_init_((jl_image_buf_t){ JL_IMAGE_KIND_NONE });
    jl_wasm_set_root_suspendable(1);
    loop = uv_default_loop();
    if (argc == 2) {
        CHECK_EQ(uv_ip4_addr("127.0.0.1", atoi(argv[1]), &address), 0);
        connect_client();
        send_byte((uv_stream_t *)&client, 'J');
        check_reply();
        CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
        return 0;
    }
    CHECK_EQ(argc, 1);
    check_tasks();
    OK("loopback echo between two Core tasks");

    start_server();
    char port[6];
    snprintf(port, sizeof(port), "%u", (unsigned)ntohs(address.sin_port));
    char *args[] = {argv[0], port, NULL};
    uv_process_options_t options = {.file = args[0], .args = args, .exit_cb = child_exit};
    CHECK_EQ(uv_spawn(loop, &child, &options), 0);
    serve_echo();
    CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
    OK("loopback echo to a child Core command");
    return 0;
}
