# HdNora Hydra delegate

Build with OpenUSD installed:

```sh
cmake -S integrations/hydra -B build-hydra -Dpxr_DIR=/path/to/usd/lib/cmake/pxr
cmake --build build-hydra
```

The delegate renders Hydra mesh prims through Nora's public C API
(`libnora_api`). Select "Nora" as the renderer in Houdini Solaris or
usdview once the plugin is on `PXR_PLUGINPATH_NAME`.
