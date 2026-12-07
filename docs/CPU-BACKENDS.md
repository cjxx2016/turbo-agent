# CPU 后端自动选择

主 server 现在使用 llama.cpp 的动态 CPU 后端：

```text
ggml-cpu-x64.dll
ggml-cpu-sse42.dll
ggml-cpu-sandybridge.dll       (AVX)
ggml-cpu-haswell.dll           (AVX2/FMA/F16C/BMI2)
ggml-cpu-skylakex.dll          (AVX512)
ggml-cpu-cannonlake.dll        (AVX512 VBMI)
ggml-cpu-cascadelake.dll       (AVX512 VNNI)
ggml-cpu-icelake.dll           (AVX512 VBMI + VNNI)
ggml-cpu-alderlake.dll         (AVX-VNNI, 无 AVX512)
```

启动时 `ggml.dll` 根据当前 CPU 的 CPUID 自动选择一个兼容后端：

- 支持 AVX-VNNI：选择 `alderlake`；
- 支持 AVX512/VNNI：选择 `cascadelake`/`icelake` 等；
- 只有 AVX2：选择 `haswell`；
- 只有 AVX：选择 `sandybridge`；
- 只有 SSE4.2 / 基线 x64：选择 `sse42` 或 `x64`。

因此同一份 server 可以运行在绝大多数 Windows x64 CPU 上，不再需要单独维护
“VNNI 版”和“无 VNNI 版”。如果某个后端出现兼容问题，可以删除对应的
`ggml-cpu-*.dll`，加载器会选择更低一级的变体。

## 依赖

- Windows x64；
- 不需要 oneAPI/SYCL/CUDA/Vulkan；
- 已自带 VC++ 运行库（msvcp140/vcruntime140/vcruntime140_1/vcomp140）。

## 查看实际选择

```powershell
Get-Process llama-server | ForEach-Object {
  $_.Modules | Where-Object {$_.ModuleName -like "ggml-cpu*"} |
    Select-Object -ExpandProperty FileName
}
```

或者查看启动日志。不同 CPU 选择不同后端，速度也会不同。
