## description

Run one command in a shell and get the merged stdout/stderr plus the exit code. The shell parameter accepts powershell (default) or cmd; write the command in the syntax of whichever you pick. User confirmation is required before executing. Commands that time out are force-killed. Build, configure and test commands default to 900000 ms (15 minutes), while other commands default to 120000 ms (2 minutes); for commands expected to run longer, pass timeout_ms explicitly or use run_in_background=true and poll with background_output. For long-lived processes that must survive across commands and calls — a dev server, a watch process — or for a short task you want to finish in the background without blocking the conversation, pass run_in_background=true: the tool does not wait, and returns a task_id, a PID and a log file path as soon as the spawn succeeds; when the command finishes, a one-line completion notice is printed at the next prompt. Afterwards use the background_output tool (pass task_id) to check status and read output, and the stop_background tool to wind it up. Always use the search tool (supports ignore_case, context_lines, output_mode) to search workspace files or file contents; NEVER invoke grep, rg, find, or Select-String directly via run_command (only piping command output to grep/Select-String or running git grep is allowed).

## description (POSIX)

Run one command in a shell and get the merged stdout/stderr plus the exit code. By default the command runs under bash (/bin/bash -c, no rc files read); only when bash is not installed does it fall back to /bin/sh. Pass shell=sh to force POSIX sh. Commands run non-interactively: stdin is /dev/null, and DEBIAN_FRONTEND=noninteractive, PIP_NO_INPUT=1, GIT_TERMINAL_PROMPT=0, PAGER=cat and similar are set, so use non-interactive flags such as -y instead of commands that wait for input. User confirmation is required before executing. Commands that time out are force-killed. Build, configure, dependency-install and test commands default to 900000 ms (15 minutes), while other commands default to 120000 ms (2 minutes); for commands expected to run longer, pass timeout_ms explicitly or use run_in_background=true and poll with background_output. Output beyond 2MB keeps only the first 1MB and the last 1MB with the omitted byte count noted in between; the command still runs to completion. For long-lived processes that must survive across commands and calls — a dev server, a watch process — or for a short task you want to finish in the background without blocking the conversation, pass run_in_background=true: the tool does not wait, and returns a task_id, a PID and a log file path as soon as the spawn succeeds; when the command finishes, a one-line completion notice is printed at the next prompt. Afterwards use the background_output tool (pass task_id) to check status and read output, and the stop_background tool to wind it up. Always use the search tool (supports ignore_case, context_lines, output_mode) to search workspace files or file contents; NEVER invoke grep, rg, or find directly via run_command (only piping command stdout to grep or running git grep is allowed).

## param.command

The command to execute; write it in the syntax of the chosen shell (PowerShell syntax by default)

## param.command (POSIX)

The command to execute; write it in the syntax of the chosen shell (Bash syntax by default; POSIX sh when bash is not installed)

## param.timeout_ms

Timeout in milliseconds. If omitted, build/configure/test commands default to 900000 (15 minutes), while other commands default to 120000 (2 minutes); explicitly raise this value or use run_in_background for long commands

## param.shell

Which shell to execute with; omit for the default powershell

## param.shell (POSIX)

Which shell to execute with. If omitted, bash (/bin/bash) is used when installed, otherwise sh (/bin/sh); sh forces POSIX sh (dash on Debian/Ubuntu, which lacks source and [[ ]]). powershell/cmd are Windows-only

## param.run_in_background

true = run in the background; return without waiting for the command to finish. Use it for long-lived processes that must survive across commands and multiple turns of calls — a dev server, a watch process — because after starting one you will go on verifying it with other commands (curl, say); also use it for a short task you want to run without blocking the current conversation, notified once it finishes. The result returns immediately after a successful spawn and contains a task_id, the child process PID and a log file path (the process's merged stdout/stderr is written to that file); when the command finishes, a one-line completion notice is printed at the next prompt. To see whether it is still alive and what it has printed, use the background_output tool (pass task_id) to check status and read output; to wind it up, use the stop_background tool. The timeout_ms parameter is meaningless in this mode and is ignored. Omit for the default false (foreground execution: wait for the command to finish and take the full output and exit code).

## param.cwd

Working directory for the command; relative or absolute both work. If omitted, the current session working directory is used. The directory must actually exist. In a session living inside an isolated worktree, directories pointing at the main checkout are rejected
