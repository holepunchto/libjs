#include <assert.h>
#include <stdbool.h>
#include <utf.h>
#include <uv.h>

#include <js.h>

static js_value_t *
run(js_env_t *env, const char *source) {
  int e;

  js_value_t *script;
  e = js_create_string_utf8(env, (utf8_t *) source, -1, &script);
  assert(e == 0);

  js_value_t *result;
  e = js_run_script(env, NULL, 0, 0, script, &result);
  assert(e == 0);

  return result;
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

  js_value_t *key;
  e = js_create_symbol(env, NULL, &key);
  assert(e == 0);

  js_value_t *one;
  e = js_create_uint32(env, 1, &one);
  assert(e == 0);

  js_continuation_scope_t *outer;
  e = js_open_continuation_variable_scope(env, key, one, &outer);
  assert(e == 0);

  js_value_t *captured;
  e = js_get_continuation_snapshot(env, &captured);
  assert(e == 0);

  e = js_close_continuation_scope(env, outer);
  assert(e == 0);

  // JavaScript finds nothing of the variables on the snapshot, and what it
  // does to the snapshot does not change them.
  js_value_t *tamper = run(
    env,
    "(snapshot) => {"
    "  const hidden = Reflect.ownKeys(snapshot).length === 0;"
    "  snapshot[0] = 2;"
    "  Object.freeze(snapshot);"
    "  return hidden;"
    "}"
  );

  js_value_t *receiver;
  e = js_get_undefined(env, &receiver);
  assert(e == 0);

  js_value_t *hidden;
  e = js_call_function(env, receiver, tamper, 1, &captured, &hidden);
  assert(e == 0);

  bool value;
  e = js_get_value_bool(env, hidden, &value);
  assert(e == 0);
  assert(value);

  js_continuation_scope_t *restored;
  e = js_open_continuation_scope(env, captured, &restored);
  assert(e == 0);

  js_value_t *result;
  e = js_get_continuation_variable(env, key, &result);
  assert(e == 0);

  uint32_t restored_value;
  e = js_get_value_uint32(env, result, &restored_value);
  assert(e == 0);
  assert(restored_value == 1);

  e = js_close_continuation_scope(env, restored);
  assert(e == 0);

  e = js_close_handle_scope(env, scope);
  assert(e == 0);

  e = js_destroy_env(env);
  assert(e == 0);

  e = js_destroy_platform(platform);
  assert(e == 0);

  e = uv_run(loop, UV_RUN_DEFAULT);
  assert(e == 0);
}
