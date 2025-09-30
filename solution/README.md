Project 2 – wsh (Custom Shell)
Student Information

Name: Soonho Chung

CS Login: schung75

Wisc ID: 9084940346

Email: schung75wisc.edu

Implementation Status

All required functionality is implemented, including interactive mode, batch mode, built-in commands, pipelines, alias expansion, and history.
The shell passes the provided test suite.

Files Changed in solution/p2
wsh.c

Global structures

Added global alias_hm (hash map for aliases)

Added global history_da (dynamic array for history)

Utility functions

xmalloc, xstrdup for safe memory allocation

is_blank_or_spaces helper

Core helpers

wsh_free() — free alias + history

clean_exit() — cleanup + exit

wsh_warn() — uniform warning/error handling

PATH helpers

normalize_path_arg() — strip surrounding quotes from path args

find_in_path() — search $PATH for executables

resolve_command() — check builtin vs external, resolve path

Built-ins

exit, path, cd, alias, unalias, which, history implemented

Central dispatch via run_builtin()

Alias expansion

First-token expansion only

Implemented with expand_alias_first_token()

Execution

exec_external() — run external commands with fork + execv

split_pipeline() / exec_pipeline() — pipeline parsing and execution with multiple processes/dup2

Command dispatch

run_line() — parse → expand alias → run builtin or external → update history

Modes

interactive_main() — read from stdin with prompt

batch_main() — read from script file without prompt

Parsing

parseline_no_subst() — tokenize input line (handles single quotes, missing closing quote detection)

Main

Initialize alias_hm, history_da, and default PATH

Run interactive or batch depending on argc

hash_map.*

Hash map implementation for alias storage (put/get/delete/print).

Used in built-ins alias, unalias, and which.

dynamic_array.*

Dynamic array implementation for command history.

Used in history builtin and run_line() post-execution logging.

utils.*

Shared constants and helper macros (e.g., error strings like INVALID_ALIAS_USE, EMPTY_PATH, etc.).

Provides standardization for error handling.

tests/

Test scripts (.run, .out, .rc, etc.) for verifying correctness of builtins, alias/history, and pipelines.

New Programs

wsh binary: runs in interactive or batch mode.

Tests: added under tests/ to verify compliance with spec.