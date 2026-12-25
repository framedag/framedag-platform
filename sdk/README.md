# FrameDAG Plugin SDK

`sdk/` contains the two language bindings of the FrameDAG plugin contract in
symmetric directories:

```text
sdk/
├── cpp/
│   ├── CMakeLists.txt          # builds libframedag_sdk.a
│   ├── include/framedag_sdk/
│   │   ├── framedag_operator.h      # stable C ABI + optional exports
│   │   ├── framedag_operator_cpp.h  # typed C++ adapter/macros
│   │   └── framedag_inference.h     # shared inference helpers
│   └── src/framedag_inference.cpp
└── python/
    ├── pyproject.toml          # package: framedag-sdk
    └── framedag_sdk/
        ├── __init__.py
        └── sdk.py              # FrameView/@operator/Event v1 helpers
```

- C++ plugins include `<framedag_sdk/framedag_operator.h>` etc. and link
  `${FRAMEDAG_PLATFORM_BUILD_DIR}/sdk/cpp/libframedag_sdk.a`.
- Python operators import `from framedag_sdk import FrameView, operator, ...`.
- The Python sandbox host/runtime lives separately in `python_sandbox/`
  (package `framedag_sandbox`), which adds both `sdk/python` and
  `python_sandbox` to `PYTHONPATH` when spawning workers.

See [../docs/PLUGIN_SDK.md](../docs/PLUGIN_SDK.md) for usage and examples.
