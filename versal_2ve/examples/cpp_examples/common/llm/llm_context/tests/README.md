# Logits row regression tests

These host tests exercise the same reader used by `vart_llm` and
`vart_llm_server`. They need a C++17 compiler, CMake and the public VART ML
tensor metadata header. No board, model archive or runtime library is required.
The target compiles the production logits reader and `ReadFloatElement` helper;
link-time dead-code removal discards unused runtime tensor operations.

From this directory, with VART ML installed:

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

For a separate VART installation, pass
`-DVART_INCLUDE_DIR=/path/to/vart/include` when configuring. For ASan/UBSan,
also pass `-DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"`.

Coverage includes the CSR82578 OLMo dimensions (50,304 logical versus 50,688
hardware vocabulary entries), Qwen vocabulary padding, prefill row selection,
sequence padding on singleton outputs, decode buffer reuse, FP32 CPU outputs,
strides, layouts and bounds. Padding has deliberately large logits so an
incorrect read would select an invalid token. Checks remain active in release
builds with `NDEBUG`.
