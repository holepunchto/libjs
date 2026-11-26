# libjs

Simple and ABI stable C bindings to V8 built on libuv. It tightly integrates with libuv, using a dedicated V8 platform implementation for scheduling platform and isolate tasks on libuv event loops.

## API

See [`include/js.h`](include/js.h) for the public API. See [`docs/abi.md`](docs/abi.md) for how the API is kept ABI stable.

### Exceptions

JavaScript exceptions are used for all error handling. A negative return value therefore indicates that an exception is either pending in the case of `js_pending_exception`, or uncaught if the JavaScript execution stack is empty and an uncaught exception handler is installed in case of `js_uncaught_exception`. Furthermore, certain functions will immediately return an error value if an exception is already pending when the function was called.

To handle a pending exception in native code, rather than defer it to JavaScript, use the `js_get_and_clear_last_exception()` function. If the exception cannot be handled, it may be rethrown with `js_throw()`. If the JavaScript execution stack becomes empty without the exception being handled, it will trigger the uncaught exception handler if installed. If no exception handler is installed and the exception isn't handled explicitly it will be swallowed.

## Building

The library is compiled against static V8 and libc++ prebuilds from <https://github.com/holepunchto/chromium-prebuilds>. By default, the prebuilds for the target are downloaded from the release of the Chromium version that the library pins, and verified against the checksums in [`cmake/prebuilds.sha256`](cmake/prebuilds.sha256).

To build against your own build of V8 instead, such as a debug or sanitizer build, check out <https://github.com/holepunchto/chromium-prebuilds> and follow the instructions on how to make a prebuild. The `prebuilds` target writes the V8 and libc++ packages to the `package/` directory of the GN output directory, from which they're found. When configuring the build tree, define the `GN_DIR` and `GN_OUT_DIR` variables, pointing them to your Chromium checkout and the GN output directory, and the prebuilds are no longer downloaded:

```sh
bare-make generate -D GN_DIR=<chromium>/src -D GN_OUT_DIR=<chromium>/src/<out>
```

For more information about the GN to CMake bridge, see <https://github.com/holepunchto/cmake-gn>.

## Alternatives

The API is designed in a way that minimises its coupling to V8, making it possible to implement ABI compatible alternatives for cases where V8 might not be ideal. We maintain several such alternatives that might be more appropriate for your use case:

- <https://github.com/holepunchto/libjsc>  
  Based on the builtin JavaScriptCore framework on Darwin.

- <https://github.com/holepunchto/libqjs>  
  Based on QuickJS.

- <https://github.com/holepunchto/libqjsng>  
  Based on QuickJS-NG.

- <https://github.com/holepunchto/libmqjs>  
  Based on Micro QuickJS.

- <https://github.com/holepunchto/libjerry>  
  Based on JerryScript.

- <https://github.com/holepunchto/libhermes>  
  Based on Hermes.

## License

Apache-2.0
