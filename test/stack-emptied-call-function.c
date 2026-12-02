#include <assert.h>
#include <stdbool.h>
#include <utf.h>
#include <uv.h>

#include <js.h>

static bool microtask_ran = false;

static int stack_emptied_calls = 0;

static js_value_t *
on_microtask(js_env_t *env, js_callback_info_t *info) {
  microtask_ran = true;

  return NULL;
}

static void
on_stack_emptied(js_env_t *env, void *data) {
  assert((intptr_t) data == 42);

  // The microtasks queued by the call have run by the time the stack is
  // emptied.
  assert(microtask_ran);

  stack_emptied_calls++;
}

int
main() {
  int e;

  uv_loop_t *loop = uv_default_loop();

  js_platform_t *platform;
  e = js_create_platform(loop, NULL, &platform);
  assert(e == 0);

  js_env_t *env;
  e = js_create_env(loop, platform, NULL, &env);
  assert(e == 0);

  js_handle_scope_t *scope;
  e = js_open_handle_scope(env, &scope);
  assert(e == 0);

  js_value_t *global;
  e = js_get_global(env, &global);
  assert(e == 0);

  js_value_t *microtask;
  e = js_create_function(env, "microtask", -1, on_microtask, NULL, &microtask);
  assert(e == 0);

  e = js_set_named_property(env, global, "microtask", microtask);
  assert(e == 0);

  js_value_t *script;
  e = js_create_string_utf8(env, (utf8_t *) "(function f() { Promise.resolve().then(microtask) })", -1, &script);
  assert(e == 0);

  js_value_t *fn;
  e = js_run_script(env, NULL, 0, 0, script, &fn);
  assert(e == 0);

  e = js_on_stack_emptied(env, on_stack_emptied, (void *) 42);
  assert(e == 0);

  e = js_call_function(env, global, fn, 0, NULL, NULL);
  assert(e == 0);

  assert(stack_emptied_calls == 1);

  e = js_close_handle_scope(env, scope);
  assert(e == 0);

  e = js_destroy_env(env);
  assert(e == 0);

  e = js_destroy_platform(platform);
  assert(e == 0);

  e = uv_run(loop, UV_RUN_DEFAULT);
  assert(e == 0);
}
