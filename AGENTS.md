> From [sumeru](https://github.com/PratyushChauhan/sumeru) by Pratyush Chauhan (MIT). If you reuse these rules, please keep this credit.

# Agent rules

## Writing code

- Change only what the task needs. Keep the diff as small as it can be while still correct.
- Use the fewest lines that do the job. A change that deletes more lines than it adds is best.
- Prefer deleting, reusing or merging code over adding new code. Do not add unrelated edits, speculative
  abstractions, or code "just in case".
- Add short comments where the intent of the code is not obvious.
- Give functions Google-style doc comments.
- Log in detail, so that debugging is easy.
- Keep the UI consistent with what already exists.
- Add tests where required and keep them updated.

## Safety rules

Adapted from Holzmann's [Power of 10](https://spinroot.com/gerard/pdf/P10.pdf) (NASA/JPL). They apply to all C++ code.

1. Simple control flow: no `goto`, no `setjmp`/`longjmp`, and no direct or indirect recursion. Early returns are fine.
2. Every loop has a fixed upper bound that a tool can see. Retry, poll, reconnect and read loops need a cap or a
   timeout. When a loop hits its cap, return an error. A loop that must not stop (a server) must be obviously endless.
3. No unbounded growth: cap every buffer, cache, queue, container and read that external input feeds. Use `reserve`
   when the size is known. No `new`, `delete`, `malloc` or `free`: containers and `std::unique_ptr` own memory.
4. Functions stay under ~60 lines, with one statement or declaration per line.
5. Check invariants: about 2 checks per non-trivial function, on parameters, return values and loop invariants. A
   failed check logs its file and line (`std::source_location`) and returns an error to the caller. It does not
   abort. Checks have no side effects. Do not add checks that can never fail.
6. Smallest scope: declare data where it is used. No mutable globals and no mutable `static` locals. Do not use one
   variable for different purposes.
7. Never drop errors silently. Return errors as values (`std::expected`). Do not throw. Mark functions that return a
   value `[[nodiscard]]`. To ignore a result on purpose, use `static_cast<void>(...)` and a comment that says why
   (not for functions such as `std::remove`, whose result you must use). clang-tidy refuses that cast on a
   `std::expected` result: log its error instead. Use the standard overloads that do not
   throw (`std::from_chars`, `std::filesystem` with `std::error_code`). Do not read a `std::optional`
   or `std::expected` (`*`, `->`, `.value()`) before you check it. No empty `catch`.
8. Use the preprocessor only for `#include`, `#pragma once` and platform splits. Use `constexpr`, `inline` functions
   and templates, not macros. No token pasting (`##`) and no variadic macros. Each `#if` gets a comment that says why.
9. No owning raw pointers. Use references, `std::span` and `std::string_view` for access you do not own, and at most
   one level of pointer (no `T**`). No pointer arithmetic, `reinterpret_cast` or C-style casts. Wrap C library
   handles (SQLite) in `std::unique_ptr` with a deleter where you get them. Avoid indirection that hides control
   flow: function pointers, `std::function`, virtual dispatch and dispatch by string. Lambdas given to templates are
   fine.
10. Zero warnings from the first commit: the compilers and clang-tidy must pass clean. If a tool gives a false
    warning, rewrite the code so that it is clearly valid.

The build compiles with `-std=c++23 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`, so any compiler warning
fails the build. `.clang-tidy` (with `WarningsAsErrors: '*'`) enforces rules 1 (`misc-no-recursion`,
`cppcoreguidelines-avoid-goto`), 2 (`bugprone-infinite-loop`), 3 and 9 (`cppcoreguidelines-owning-memory`,
`cppcoreguidelines-no-malloc`, `cppcoreguidelines-pro-type-reinterpret-cast`,
`cppcoreguidelines-pro-type-cstyle-cast`, `cppcoreguidelines-pro-bounds-pointer-arithmetic`), 4
(`readability-function-size` with `LineThreshold: 60`), 6 (`cppcoreguidelines-avoid-non-const-global-variables`), 7
(`bugprone-unused-return-value`, `bugprone-empty-catch`, `bugprone-unchecked-optional-access`, `cert-err33-c`) and 8
(`cppcoreguidelines-macro-usage`). Mark a justified exception with `// NOLINTNEXTLINE(<check>) -- <reason>` on the
line before it. Log each best-effort failure that you ignore, so that it stays visible.

## Documentation

- Before you plan or implement, look through `docs/` and read the files that apply to the task (architecture,
  workflow, contracts, operations, related services).
- If no doc applies, inspect the code instead and record that the docs have a gap.
- Keep the docs current with every change.
- For each bug you fix, write a short note: what broke, the fix, and how often it happened (first occurrence,
  recurring in prod, N reports). This makes repeat bugs fast to solve.

## Tools and tracking

- Use `gh` for GitHub tasks.
- This is a personal project: put deferred follow-ups and PR-scoped hardening work in GitHub issues (`gh issue
  create`), not Plane or Linear. Cite the issue numbers in PRs. Never leave a follow-up only in chat.

## Pull requests

- A PR that ships a feature or changes a state needs visual evidence: a short screen recording and/or screenshots
  of the main path and of every state it touches (empty, loading, error, success, flag or route variants).
- Put the evidence in the GitHub PR body. Do not commit large videos.
- For backend-only changes, show a command and its response, or a 10-second clip that reproduces the behavior.
- Pure docs or chore PRs need no evidence.
- If a screenshot does not make the change obvious, annotate it: outline the changed area and label the state
  (before/after, rest/hover, empty/error, desktop/narrow, or a measured size). Host annotated images in the PR
  body, not in the repo. Skip annotation when the shot is already clear.

## Communication

- Write in ASD-STE100 Simplified Technical English: short, direct sentences.
