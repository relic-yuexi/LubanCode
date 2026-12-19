## description

Check the status and output of background commands (the ones started with run_command run_in_background:true), as well as the status and terminal conclusion of background subagents in this session. Without task_id it lists a summary of every background command and background subagent: task_id, status, command or title, PID and log file path. With task_id it returns that task's details: for a background command it includes the last tail_lines lines of the log file (50 by default, readable while still running); for a background subagent it returns a progress summary while running, or its full conclusion once finished. After starting a background command, use this tool to check progress or results instead of assembling your own tail command; when waiting only for background subagent conclusions, end your current reply and let the host deliver them automatically instead of polling in a loop.

## param.task_id

The background task id to look up (the id string returned by run_command in background mode, or the numeric string of a background subagent). Omit it to list a summary of all background tasks.

## param.tail_lines

How many lines to read from the end of the log file; 50 by default. Only used when task_id is given; <=0 means read the whole file (capped at 64KB).
