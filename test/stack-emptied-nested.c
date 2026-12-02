#include <assert.h>
#include <utf.h>
#include <uv.h>

#include <js.h>

static int stack_emptied_calls = 0;

static js_value_t *
on_call(js_env_t *env, js_callback_info_t *info) {
  int e;

  size_t argc = 1;
  js_value_t *argv[1];

  e = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(e == 0);

  js_value_t *global;
  e = js_get_global(env, &global);
  assert(e == 0);

  // A call into JavaScript from within JavaScript leaves the stack in use.
  e = js_call_function(env, global, argv[0], 0, NULL, NULL);
  assert(e == 0);

  assert(stack_emptied_calls == 0);

  return NULL;
}

static void
on_stack_emptied(js_env_t *env, void *data) {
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

  js_value_t *nested;
  e = js_create_function(env, "nested", -1, on_call, NULL, &nested);
  assert(e == 0);

  e = js_set_named_property(env, global, "nested", nested);
  assert(e == 0);

  js_value_t *script;
  e = js_create_string_utf8(env, (utf8_t *) "(function f() { nested(function g() {}) })", -1, &script);
  assert(e == 0);

  js_value_t *fn;
  e = js_run_script(env, NULL, 0, 0, script, &fn);
  assert(e == 0);

  e = js_on_stack_emptied(env, on_stack_emptied, NULL);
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
