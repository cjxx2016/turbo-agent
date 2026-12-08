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

`ta update` runs `update.ps1`; the updater reads the latest release from
`cjxx2016/turbo-agent`, downloads the first `.zip` asset, waits for the client
to exit, stops the sibling server when present, replaces files in the running
exe's directory, and prints the new version in green. It does not restart.
