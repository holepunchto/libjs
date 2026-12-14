#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <utf.h>
#include <uv.h>

#include <js.h>

static int typed_calls = 0;

void *
on_typed_call(js_value_t *receiver, js_typed_callback_info_t *info) {
  typed_calls++;

  return (void *) 42;
}

js_value_t *
on_untyped_call(js_env_t *env, js_callback_info_t *info) {
  int e;

  js_value_t *result;
  e = js_create_external(env, (void *) 43, NULL, NULL, &result);
  assert(e == 0);

  return result;
}

int
main() {
  int e;

  uv_loop_t *loop = uv_default_loop();

  js_platform_options_t options = {
    .trace_optimizations = true,
  };

  js_platform_t *platform;
  e = js_create_platform(loop, &options, &platform);
  assert(e == 0);

  js_env_t *env;
  e = js_create_env(loop, platform, NULL, &env);
  assert(e == 0);

  js_handle_scope_t *scope;
  e = js_open_handle_scope(env, &scope);
  assert(e == 0);

  js_callback_signature_t signature = {
    .result = js_external,
    .args_len = 1,
    .args = (int[]){
      js_object,
    },
  };

  js_value_t *fn;
  e = js_create_typed_function(env, "hello", -1, on_untyped_call, &signature, on_typed_call, NULL, &fn);
  assert(e == 0);

  js_value_t *global;
  e = js_get_global(env, &global);
  assert(e == 0);

  e = js_set_named_property(env, global, "hello", fn);
  assert(e == 0);

  js_value_t *script;
  e = js_create_string_utf8(env, (utf8_t *) "() => { let j; for (let i = 0; i < 10000; i++) j = hello(); return j }", -1, &script);
  assert(e == 0);

  js_value_t *run;
  e = js_run_script(env, NULL, 0, 0, script, &run);
  assert(e == 0);

  js_value_t *result;

  while (typed_calls == 0) {
    e = js_call_function(env, global, run, 0, NULL, &result);
    assert(e == 0);
  }

  void *value;
  e = js_get_value_external(env, result, &value);
  assert(e == 0);

  assert((uintptr_t) value == 42);

  e = js_close_handle_scope(env, scope);
  assert(e == 0);

  e = js_destroy_env(env);
  assert(e == 0);

  e = js_destroy_platform(platform);
  assert(e == 0);

  e = uv_run(loop, UV_RUN_DEFAULT);
  assert(e == 0);
}
