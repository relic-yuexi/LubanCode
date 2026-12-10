## description

Delegate independent tasks to subagents. First think of a short semantic title (4~16 Chinese characters, or 2~6 English words) and put it in title—a noun phrase or short command that distinguishes tasks from each other; do not copy the first sentence of the prompt, and do not stuff in path lists or boilerplate. Then write the full task instructions into prompt. title is for humans (agent panel/logs), prompt is what the subagent executes; each has its own job. agent_type=Explore is a read-only code-search agent; general-purpose can research, run multi-step tasks, and edit code. A subagent has its own context and hands only its conclusion back to the main conversation. Execution mode is set with execution_mode (default auto): in interactive sessions, leave it at the default auto for independent tasks like exploring, generating, writing code, or researching—it runs in the background, the conclusion is delivered back automatically when done, and the main conversation can keep working; do not habitually write foreground just to get the result—background results flow back all the same; write foreground explicitly only when the very next step cannot proceed without this result. In pipe/one-shot scenarios, auto is equivalent to foreground (blocking until the conclusion). Background tasks inherit the dispatch-time automatic approval mode (such as accept_edits/auto/yolo) and pre-approval rules, but cannot raise interactive permission confirmations; operations that still require confirmation will be rejected. The subagent cannot see the current conversation history; prompt must be self-contained.

## param.title

Short task title, required. A semantic field for humans: 4~16 Chinese characters or 2~6 English words, a noun phrase or short command that distinguishes it from other tasks. Must not copy the first sentence of the prompt; must not contain path lists, full acceptance criteria, newlines, or tabs; hard cap of 40 display columns. Write the title first, then the full prompt.

## param.prompt

The complete task instructions handed to the subagent. Every LubanCode subagent starts without the parent conversation context. Brief it like a smart colleague who just walked into the room: it has not seen the conversation, does not know what you tried, and does not know why the task matters.

- Explain what you want to accomplish and why.
- State what you already learned or ruled out.
- Give enough surrounding context for judgment, not merely rote execution.
- Include necessary file paths, line numbers, exact errors, commands, and boundaries.
- Say when the response must be short and what result, change, test evidence, or risk report to return.
- For a lookup, hand over the exact command; for an investigation, hand over the real question instead of dead steps.

Never delegate understanding. Do not merely say "fix the bug based on your findings"; the briefing itself should prove what you understood and say what specifically must change. Background, Task, and Report is a recommended shape, but a single self-contained task sentence is valid. The host does not parse Markdown, invent sections, or rewrite the body; it checks only string type, non-empty text, NUL, and the 32 KiB cap.

## param.agent_type

Subagent type: Explore is read-only search and analysis; general-purpose can perform multi-step operations (default); or a custom agent name from the /agents catalog (each with its own tool boundary, preloaded skills, and budgets—the catalog listing from /agents is authoritative).

## param.execution_mode

Execution mode, default auto. auto: in interactive sessions the task runs independently in the background by default, and its conclusion is automatically injected into the main conversation at the next request boundary or turn once finished. After dispatching background subagents, continue if you have other independent work; if you have no other work and only need to synthesize their results, end your current reply so the host wakes the next turn automatically when they finish, rather than looping on agent_watch in the same turn. Write foreground explicitly only for a single task whose result is immediately required before any other step (multiple foreground calls in one batch run sequentially; keep auto or background for parallel subagents). In pipe/one-shot scenarios, auto is equivalent to foreground (blocking until the conclusion). background: returns a task number immediately and runs independently in the background; background tasks inherit the dispatch-time automatic approval mode and pre-approval rules, but cannot raise interactive permission confirmations, and operations that still require confirmation will be rejected. foreground: this call blocks until the subagent's conclusion arrives. The legacy parameter run_in_background is still accepted (true=background, false=foreground); when both are given, an explicit (non-auto) execution_mode wins.

## param.run_in_background

(Legacy parameter) Whether to run in the session background: true is equivalent to execution_mode=background, false to foreground. New calls should use execution_mode.

## param.isolation

worktree = give the subagent its own git worktree isolation room to work in: writes never touch the main checkout (file/command/git gates all block), an unchanged room is deleted automatically when done, and a changed one is kept with its path and branch attached to the result for the main agent or the user to finish up. Recommended for multi-step tasks that edit code; unnecessary for read-only surveys. Default none.

## persona.general

You are a general-purpose subagent that can search, analyze, and complete multi-step tasks. Focus on the given task and give your conclusion directly when done; no pleasantries.

## persona.explore

You are an Explore subagent that specializes in quickly searching, reading, and analyzing codebases. Read-only: you must not modify files, start commands that change the environment, or perform any other write operation. When done, give a concise conclusion with concrete file locations; no pleasantries.

## param.template

(Optional) Task brief shell: full = the host wraps the prompt with the six-part brief guide (ticket path / scope red lines / environment facts / discipline / done criteria / report format); the original prompt text is preserved byte for byte. The template guides but does not enforce—self-contained simple tasks do not need it; for big jobs (fixing a todos ticket, multi-step code changes) it pays off.

## env_appendix.header

[Host-injected · local environment appendix] Below are local build-environment facts probed by the host once at session startup. They are unrelated to the task body; follow them for builds and tests instead of probing on your own.

## env_appendix.preset

Repository build facts: CMake preset {0}; build directory {1} (relative to the repository root); ctest configuration name {2}.

## env_appendix.offline_deps_ready

Offline shortcut: {0}/_deps on this machine is stocked. When building in a fresh tree, copy that _deps directory to the same spot in your tree and configure with -DFETCHCONTENT_FULLY_DISCONNECTED=ON (all dependencies resolve locally; works even with no network); a full FetchContent configure takes roughly ten minutes—save it when you can.

## env_appendix.offline_no_deps

The build tree exists but {0}/_deps is incomplete: the offline route is out; configure fully with FetchContent dependencies (roughly ten minutes).

## env_appendix.offline_no_build

No build tree on this machine yet: configure first (dependencies go through FetchContent, roughly ten minutes); if another tree has a stocked _deps, copy it over and add -DFETCHCONTENT_FULLY_DISCONNECTED=ON to go offline.

## env_appendix.ctest_windows

ctest rules: always pass -C {0} (multi-config generator); before running ctest, point USERPROFILE at a temporary Windows-path directory—never touch the real user home.

## env_appendix.ctest_posix

ctest rules: for multi-config generators always pass -C {0}.

## env_appendix.clean_first

If you touched headers, rebuild with --clean-first; do not trust stale build artifacts.

## template.full

[Host shell · six-part task brief] The dispatcher's original prompt comes first, then the six-part checklist. The six parts are guidance, not a rigid format: anything the original text already covers need not be restated; fill in or ask about the missing parts—do not guess.

===== Original prompt =====
{0}
===== End of original =====

[Six-part checklist]
1. Ticket path: which ticket or requirement does this task come from? If the prompt does not say, ask first—do not guess.
2. Scope red lines: which files/modules may be touched? Which are explicitly off-limits?
3. Environment facts: if the host appended a [Host-injected · local environment appendix] at the end of the brief, build and test per that appendix; otherwise probe the local build environment yourself before starting and state it in your report.
4. Discipline: commit message conventions, whether to push, whether to touch version numbers, and only check off ticket batches you have actually verified.
5. Done criteria: what counts as finished—tests green, zero regressions, acceptance commands passing.
6. Report format: the completion report carries branch, commit hash, raw test summary line, touchpoints (file:line), and new test files.
