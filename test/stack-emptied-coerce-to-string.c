#include <assert.h>
#include <utf.h>
#include <uv.h>

#include <js.h>

static int stack_emptied_calls = 0;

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

  js_value_t *script;
  e = js_create_string_utf8(env, (utf8_t *) "({ toString() { return \"foo\" } })", -1, &script);
  assert(e == 0);

  js_value_t *object;
  e = js_run_script(env, NULL, 0, 0, script, &object);
  assert(e == 0);

  e = js_on_stack_emptied(env, on_stack_emptied, NULL);
  assert(e == 0);

  js_value_t *string;
  e = js_coerce_to_string(env, object, &string);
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
