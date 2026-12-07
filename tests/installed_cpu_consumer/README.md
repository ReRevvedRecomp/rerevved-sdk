# Installed plugin ABI check

This standalone project proves that an installed SDK exposes the GPU plugin ABI
through rex::runtime. It has no SDK source injection and links only rex::runtime
after find_package(rexglue 0.24.0 REQUIRED CONFIG).

Configure it with an installed SDK prefix that satisfies the 0.24.0 minimum. For a multi-config
generator:

    cmake -S tests/installed_cpu_consumer -B out/installed_cpu_consumer -DCMAKE_PREFIX_PATH=C:/path/to/rexglue
    cmake --build out/installed_cpu_consumer --config Release

For a single-config generator, add -DCMAKE_BUILD_TYPE=Release during
configure and omit --config Release during build.

On Windows, stage the matching configuration's rexgpu-xenos plugin DLL beside
rexruntime_plugin_abi_check along with its required DLL dependencies and the
installed runtime DLLs, then pass the plugin's absolute path to the checker:

    out/installed_cpu_consumer/Release/rexruntime_plugin_abi_check.exe C:/path/to/rexgpu-xenos.dll

The checker validates the ABI 4 export and factory descriptor checks and
constructs both backend objects without setup. It requires a Windows plugin
built with both `REXGLUE_USE_D3D12=ON` and `REXGLUE_USE_VULKAN=ON`; the default
Windows SDK build has Vulkan off and cannot pass this check.
