# Windows C++ Build And Test

Use this workflow when configuring, building, or testing a C++ project on Windows.

1. Inspect the project build files and available compiler before configuring.
2. If CMake selects a broken Intel oneAPI compiler, configure with `-DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl` after the Visual Studio environment is available.
3. Do not pipe build commands through Unix tools such as `tail`. Read the command output directly.
4. Run each test process separately when its exit code matters. In `cmd.exe`, `%ERRORLEVEL%` in a compound command using `&` is expanded before the commands run. Use separate tool calls or an `if errorlevel 1` check.
5. Check both expected output and process exit code for success and failure cases.
6. Re-open changed source and run the smallest relevant regression set before reporting completion.