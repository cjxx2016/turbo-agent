# 模型自动下载

`start-agent.bat` 在启动服务器前检查 `server/config/common.env` 中的：

- `MODEL`
- `MODEL_SHARD2`
- `MMPROJ`

如果任一文件缺失或大小为 0，会显示缺失路径并询问：

```text
Download missing models from ModelScope now? [Y/N, default Y in 3s]
```

- 3 秒无输入：默认下载；
- `N`：取消，不启动服务器；
- `Y`：运行 `server\model-download.exe`，完成后继续启动。

## 下载来源

默认使用 Unsloth 的 ModelScope GGUF 仓库：

```text
https://modelscope.cn/models/unsloth/Qwen4-35B-A3B-GGUF
```

配置项：

```ini
DOWNLOAD_BASE=https://modelscope.cn
DOWNLOAD_REPO=unsloth/Qwen4-35B-A3B-GGUF
DOWNLOAD_REVISION=master
DOWNLOAD_DIR=UD-IQ3_XXS
DOWNLOAD_MODEL_PATH=UD-IQ3_XXS/Qwen4-35B-A3B-UD-IQ3_XXS-00001-of-00002.gguf
DOWNLOAD_MODEL2_PATH=UD-IQ3_XXS/Qwen4-35B-A3B-UD-IQ3_XXS-00002-of-00002.gguf
DOWNLOAD_MMPROJ_PATH=mmproj-F16.gguf
```

本地目标路径来自 `MODEL`、`MODEL_SHARD2`、`MMPROJ`，相对于 `server\` 目录。

## 下载器

`server\model-download.exe` 是原生 C++17 / WinHTTP 程序，不依赖 Python 或额外运行环境。

- 8 路 HTTP Range 并发；
- 每个分片写独立的 `.partN` 进度文件，可断点续传；
- 下载前探测 Content-Range 总大小并检查磁盘空间；
- 需要重新开始某文件时，删除对应 `*.download` 和 `*.download.part*` 文件即可。

常用命令：

```bat
server\model-download.exe --config server\config\common.env --check
server\model-download.exe --config server\config\common.env
server\model-download.exe --config server\config\common.env --clean
```

`--check` 只检查文件是否存在，不联网；退出码 0 表示齐全，1 表示有缺失。
`--clean` 只删除未完成的 `*.download` 和 `*.download.part*`，不会碰已完成的模型文件。

临时文件采用 `.download` 名称和稀疏分配；即使预分配了完整逻辑大小，实际磁盘占用只随
已下载数据增长。下载完成后才会原子改名为正式 `.gguf`。

如果取消下载后 Windows 提示文件被占用：

1. 关闭所有 turbo-agent / llama-server / 下载器窗口；
2. 任务管理器确认没有 `model-download.exe`；
3. 运行 `--clean`，或稍等杀毒/索引扫描结束后删除 `.download`；
4. 也可以保留 `.download` 和 `.partN`，下次启动会自动续传。

## 说明

- 模型约 29.6 GB（IQ3 两个分片 + mmproj）；下载耗时取决于网络。
- 下载完成后才启动 llama-server，避免服务器加载半截文件。
- 文件完整性目前按大小/存在性检查，不额外计算 SHA-256；如需要可扩展。
