# 3×128K Q4 KV + Vision 实测

测试机：Intel Core Ultra 7 265K（20 线程），31.4 GB RAM，Windows 10 19045。
服务：本包 `server/llama-server.exe`，`--parallel 3`、`--ctx-size 393216`、
`--kv-unified-per-slot 131072`、`--cache-type-k q4_0`、`--cache-type-v q4_0`、
`--flash-attn on`、`--mmproj mmproj-F16.gguf`、MTP speculative decoding。
测速请求使用 `reasoning_effort=off`；短请求 `max_tokens=128`（并发 96），
长 prompt 3037 tokens。

## 结果

| 模型 / 配置 | 初始 RSS | 跑完后 RSS | 可用内存 | 单发 | 3 并发（每路） | 聚合 | prompt |
|---|---:|---:|---:|---:|---:|---:|---:|
| IQ3_XXS 1×8K | 7.5 GB | 17.5 GB | 7.0 GB | 8.9 tok/s（冷） | — | — | ~102 tok/s |
| IQ3_XXS 1×128K | 8.7 GB | 18.8 GB | 5.7 GB | 20.0 tok/s | — | — | ~107 tok/s |
| IQ3_XXS 3×128K | 11.5 GB | 22.8 GB | 2.4 GB | 19.3 tok/s | 11.2–11.5 tok/s | 33.5 tok/s | ~106 tok/s |
| Ora-3.5bpw 3×128K | 8.7 GB | 19.5 GB | 5.2 GB | 22.6 tok/s（热） | 13.0–13.2 tok/s | 38.8 tok/s | ~101 tok/s |

RSS 为 llama-server 的 WorkingSet；Private 分别约 12.1 GB（IQ3 3×128K）和
10.9 GB（Ora 3×128K）。3×128K q4 KV 相对 1×128K 只增加约 3–5 GB 私有内存，
因为该模型是混合注意力（`full_attention_interval=4`），并非 41 层全量 KV。

## 视觉

`/props` 返回 `modalities.vision=true`。在实际 3 槽 Ora 服务上发送
64×64 PNG 的 `image_url` 请求成功：31 completion tokens / 2.42 s，
RSS 18.8 GB。默认单图最多 2116 image tokens（可调），真实图片会比测试图
多消耗 prompt 处理时间和 KV；3 槽并发图片请求会进一步增加内存压力。

## 注意事项

- 3×128K 启动时日志会出现 `common_fit_params: failed to fit params ... abort`
  的自动 fit 警告；显式参数下服务仍能启动，但说明内存余量很小。IQ3 跑完 3 并发
  后只剩约 2.4 GB 可用内存，其他应用/大图会触发换页或失败。Ora 约 5.2 GB，
  更安全。
- prompt 处理约 100 tok/s；填满 128K 需要约 20 分钟，实际代理请求的 prompt
  远小于此。
- 并发 3 路时单路速度从 ~20–22 tok/s 降到 ~11–13 tok/s，但聚合吞吐提高到
  ~34–39 tok/s。
- 模型权重是 mmap，RSS 会随着使用逐渐上升；上表“跑完后”是短请求 + 3K prompt
  + 3 并发之后的值。

## Ora-3.5bpw 评估

`D:\models\Qwen4-35B-A3B-Ora-3.5bpw` 是 `qwen4exp` 架构的两分片 GGUF，
file_type 23，总大小约 27.0 GB（IQ3_XXS 约 28.7 GB）。它可以直接被当前
llama-server 加载，mmproj 和 `Qwen4-35B-A3B.jinja` 模板兼容；3×128K q4 +
vision 正常运行。

- 内存：比 IQ3 少约 3 GB（3 并发后 19.5 vs 22.8 GB）。
- 速度：热机单发 22.6 vs 19.3 tok/s，3 并发聚合 38.8 vs 33.5 tok/s；
  prompt 处理约 101 vs 106 tok/s。差异不大，Ora 略快且更省内存。
- 质量未做基准；Ora 是 3.5bpw 量化，精度/风格可能与 IQ3_XXS 不同。若要切换，
  把 `server/config/common.env` 的 `MODEL` 指向 Ora 的第一分片即可（第二分片
  会自动加载），`duel.env` 已设置 q4_0 K/V。
- 结论：**能跑，效率略优于当前 IQ3_XXS，且内存更宽裕**；建议在实际创意任务上
  对比输出质量后再决定是否替换默认模型。
