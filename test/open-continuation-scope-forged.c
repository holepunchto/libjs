#include <assert.h>
#include <stdbool.h>
#include <string.h>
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

static js_value_t *
call(js_env_t *env, js_value_t *fn, js_value_t *arg) {
  int e;

  js_value_t *receiver;
  e = js_get_undefined(env, &receiver);
  assert(e == 0);

  js_value_t *result;
  e = js_call_function(env, receiver, fn, 1, &arg, &result);
  assert(e == 0);

  return result;
}

static void
expect_uint32(js_env_t *env, js_value_t *symbol, uint32_t expected) {
  int e;

  js_value_t *result;
  e = js_get_continuation_variable(env, symbol, &result);
  assert(e == 0);

  uint32_t value;
  e = js_get_value_uint32(env, result, &value);
  assert(e == 0);

  assert(value == expected);
}

static void
expect_rejected(js_env_t *env, js_value_t *key, js_value_t *forged) {
  int e;

  js_continuation_scope_t *scope;
  e = js_open_continuation_scope(env, forged, &scope);
  assert(e != 0);

  js_value_t *error;
  e = js_get_and_clear_last_exception(env, &error);
  assert(e == 0);

  js_value_t *type_error = run(env, "TypeError");

  bool is_type_error;
  e = js_instanceof(env, error, type_error, &is_type_error);
  assert(e == 0);
  assert(is_type_error);

  // No scope was opened, so the current snapshot is unchanged.
  expect_uint32(env, key, 1);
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

  js_value_t *two;
  e = js_create_uint32(env, 2, &two);
  assert(e == 0);

  // Plain values, including one laid out like the variables a snapshot holds
  // and one that runs code when read, are not snapshots.
  js_value_t *forge = run(env, "(key) => [key, 2]");
  expect_rejected(env, key, call(env, forge, key));

  js_value_t *trap = run(env, "(key) => { const a = []; Object.defineProperty(a, 0, { get() { throw new Error('trap') } }); return a }");
  expect_rejected(env, key, call(env, trap, key));

  expect_rejected(env, key, run(env, "({})"));
  expect_rejected(env, key, two);

  // Neither is a proxy for a real snapshot.
  js_value_t *proxy = run(env, "(snapshot) => new Proxy(snapshot, {})");
  expect_rejected(env, key, call(env, proxy, captured));

  // A rejection leaves a pending exception in place.
  e = js_throw_error(env, NULL, "boom");
  assert(e == 0);

  js_continuation_scope_t *rejected;
  e = js_open_continuation_scope(env, two, &rejected);
  assert(e != 0);

  js_value_t *error;
  e = js_get_and_clear_last_exception(env, &error);
  assert(e == 0);

  js_value_t *message;
  e = js_get_named_property(env, error, "message", &message);
  assert(e == 0);

  utf8_t text[16];
  e = js_get_value_string_utf8(env, message, text, sizeof(text), NULL);
  assert(e == 0);
  assert(strcmp((char *) text, "boom") == 0);

  e = js_close_continuation_scope(env, outer);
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
