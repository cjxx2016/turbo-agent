# turbo-agent release package

The GitHub release asset is a zip containing the client at its root:

```text
turbo-agent.exe
prompts/
skills/
TURBO-AGENT-README.md
ta.cmd
run-agent.bat
install-ta.ps1
update.ps1
VERSION
```

The version reported by `turbo-agent --version` comes from the `VERSION` file
next to the executable, falling back to the version compiled into the binary.
Edit `VERSION` (for example to `0.6.0`) to repeat an update test without
rebuilding; the updater replaces it with the release's version. Delete the
file to use the compiled version. The updater reuses the Windows Internet
proxy settings by default; an existing HTTPS_PROXY environment variable takes
precedence.

`ta update` runs `update.ps1`; the updater reads the latest release from
`cjxx2016/turbo-agent`, downloads the first `.zip` asset, waits for the client
to exit, stops the sibling server when present, replaces files in the running
exe's directory, and prints the new version in green. It does not restart.
