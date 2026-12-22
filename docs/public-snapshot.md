# Public snapshot

`PratyushChauhan/transcriptdb-public` is the public copy of this private repository. Each update is one commit that
holds the full tree of private `main`, with private values replaced by placeholders. The private history is never
pushed. The commit message names the private commit.

| Public commit | Private commit | Date |
|---|---|---|
| `0ddf8dc` | `349cb80` (TypeScript) | 2026-12-17 |
| `ede259f` | `b547d9b` (C++ port) | 2026-12-21 |

Add a row for the last update when you make the next one. A snapshot cannot name its own commit.

## What is replaced

| Private value | Placeholder |
|---|---|
| Tailscale IP of the server | `100.x.y.z` |
| Tailnet name | `<tailnet>` |
| MacBook, Windows and backup server host names | `macbook-air`, `windows-desktop`, `backup-server` |
| The line in `PLAN.md` on where follow-ups are tracked | A line that says `#N` points to the private repository |
| Two SHA-256 values in `tests/ops_test.cpp` | The values for the placeholder host name (see "Test hashes") |

Do not write the private values in this file: it goes into the snapshot too.

## Scripts

The scripts are on archlinux in `build/scratch/public/`, which git ignores. `sanitize.py` holds the private values, so
do not commit it.

- `sanitize.py <tree>`: does the replacements above and prints each file that it changes.
- `realcheck.py <tree>`: looks for the values from `~/.config/transcriptdb` in the tree. It prints a count and, for
  each hit, only the length, a 4-character prefix and a hash.
- `oracle-onboard.ts`: computes the test hashes with the TypeScript version.

If the folder is gone, compare private `349cb80` with public `0ddf8dc`. The diff shows every replacement except the
test hashes.

## Update steps

Run these from the root of the private repository, after the merge to `main`.

1. Make the tree. Delete the old files first, so that files removed from `main` also go away.

   ```sh
   P=build/scratch/public
   git fetch origin
   command rm -rf $P/pub
   git clone https://github.com/PratyushChauhan/transcriptdb-public.git $P/pub
   git -C $P/pub rm -rq .
   git archive origin/main | tar -x -C $P/pub
   python3 -I $P/sanitize.py $P/pub
   git -C $P/pub add -A
   ```

2. Read the full diff against private `main`. Only the replacements may differ. Read the new text in `docs/` as well:
   a new host name, IP, email or home path needs a new line in `sanitize.py`.

   ```sh
   command rm -rf $P/main && mkdir $P/main
   git archive origin/main | tar -x -C $P/main
   diff -r -u -x .git $P/main $P/pub
   ```

3. Scan the tree. `realcheck.py` must find 0 values. gitleaks must find only the known test fixtures (9 in `ede259f`,
   all in `tests/`). Check each new finding by hand. gitleaks is not on the `PATH`: the binary is in
   `build/scratch/scan/gitleaks-bin/`.

   ```sh
   python3 -I $P/realcheck.py $P/pub
   build/scratch/scan/gitleaks-bin/gitleaks dir --redact $P/pub
   ```

4. Build the sanitized tree and run the tests. The replacements change a test, so a pass on `main` is not enough.

   ```sh
   (builtin cd $P/pub && cmake --preset dev && cmake --build --preset dev && ctest --preset dev)
   ```

5. Commit with the GitHub noreply address as author **and** committer. The email in the local git config is private.

   ```sh
   git -C $P/pub -c user.name="Pratyush Chauhan" \
     -c user.email="109033080+PratyushChauhan@users.noreply.github.com" commit
   git -C $P/pub log -1 --format='%an <%ae> | %cn <%ce>'
   ```

6. Push without force, then make sure that GitHub secret scanning shows no alert.

   ```sh
   git -C $P/pub push origin HEAD:main
   gh api repos/PratyushChauhan/transcriptdb-public/secret-scanning/alerts --jq length
   ```

A pushed commit can be copied or cached at once. If a secret goes public, revoke it first, then clean the repository.

## Test hashes

The test "onboarding scripts are byte-identical to the TS templates" hashes scripts that contain a host name, so the
placeholder changes two hashes. Take the new values from the TypeScript version, not from the C++ output. Otherwise the
test only compares the C++ code with itself.

They need new values only if the placeholder or the test input changes. Extract `349cb80` to a folder and run
`oracle-onboard.ts <folder> <host> <key>` with bun, where `<key>` is `kKey` from the test. `createOnboarding` writes a
token and two scripts to the config folder, so set `HOME` and `TRANSCRIPTDB_CONFIG` to a temp folder. As a check, the
private host name must give the hashes that are in the private test.
