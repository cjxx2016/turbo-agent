# turbo-agent

极简、高效的本地 LLM 编码代理（类 Claude Code），C++17 实现，兼容 OpenAI Chat Completions 与 Anthropic Messages API。

它不加载模型、不做推理，只负责 Agent 循环：拆解任务、调用工具并持续推进，直到任务完成。
