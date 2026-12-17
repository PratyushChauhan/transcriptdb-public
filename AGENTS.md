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
