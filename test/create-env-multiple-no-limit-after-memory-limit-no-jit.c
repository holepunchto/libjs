#include <assert.h>
#include <uv.h>

#include <js.h>

static void
create_and_destroy_env(uv_loop_t *loop, js_platform_t *platform, size_t memory_limit) {
  int e;

  js_env_options_t options = {
    .version = 0,
    .memory_limit = memory_limit,
  };

  js_env_t *env;
  e = js_create_env(loop, platform, &options, &env);
  assert(e == 0);

  e = js_destroy_env(env);
  assert(e == 0);

  e = uv_run(loop, UV_RUN_DEFAULT);
  assert(e == 0);
}

int
main() {
  int e;

  uv_loop_t *loop = uv_default_loop();

  js_platform_options_t options = {
    .disable_optimizing_compiler = true,
  };

  js_platform_t *platform;
  e = js_create_platform(loop, &options, &platform);
  assert(e == 0);

  create_and_destroy_env(loop, platform, 64 * 1024 * 1024);
  create_and_destroy_env(loop, platform, 0);

  e = js_destroy_platform(platform);
  assert(e == 0);

  e = uv_run(loop, UV_RUN_DEFAULT);
  assert(e == 0);
}
