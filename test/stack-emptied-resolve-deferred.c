#include <assert.h>
#include <stdbool.h>
#include <utf.h>
#include <uv.h>

#include <js.h>

static bool reaction_ran = false;

static bool stack_emptied_after_reaction = false;

static js_value_t *
on_reaction(js_env_t *env, js_callback_info_t *info) {
  reaction_ran = true;

  return NULL;
}

static void
on_stack_emptied(js_env_t *env, void *data) {
  if (reaction_ran) stack_emptied_after_reaction = true;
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

  js_value_t *reaction;
  e = js_create_function(env, "reaction", -1, on_reaction, NULL, &reaction);
  assert(e == 0);

  e = js_set_named_property(env, global, "reaction", reaction);
  assert(e == 0);

  js_deferred_t *deferred;
  js_value_t *promise;
  e = js_create_promise(env, &deferred, &promise);
  assert(e == 0);

  e = js_set_named_property(env, global, "promise", promise);
  assert(e == 0);

  js_value_t *script;
  e = js_create_string_utf8(env, (utf8_t *) "promise.then(reaction)", -1, &script);
  assert(e == 0);

  e = js_run_script(env, NULL, 0, 0, script, NULL);
  assert(e == 0);

  e = js_on_stack_emptied(env, on_stack_emptied, NULL);
  assert(e == 0);

  js_value_t *value;
  e = js_get_undefined(env, &value);
  assert(e == 0);

  // Resolving from native code with nothing on the stack performs a microtask
  // checkpoint, which runs the reaction.
  e = js_resolve_deferred(env, deferred, value);
  assert(e == 0);

  assert(reaction_ran);
  assert(stack_emptied_after_reaction);

  e = js_close_handle_scope(env, scope);
  assert(e == 0);

  e = js_destroy_env(env);
  assert(e == 0);

  e = js_destroy_platform(platform);
  assert(e == 0);

  e = uv_run(loop, UV_RUN_DEFAULT);
  assert(e == 0);
}
