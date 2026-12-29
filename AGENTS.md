# Contributor & Agent Workflow (`lune-blood`)

## Autonomy: Fix Gaps End-to-End
When you encounter a missing `@lune/*` API, serialization edge case, bug, or parity gap in `lune-blood`, you are encouraged and authorized to fix it via **branch -> PR -> local tests -> self-merge -> atomic install**:

1. Check open PRs first (`gh pr list -R adityuhkapoor/lune-blood`) so you do not duplicate active work.
2. Branch from `origin/main` (`git fetch origin && git checkout -b <type>/<topic> origin/main`).
3. Implement the fix with regression tests (`lune_blood_tests.blood` / `tests/`).
4. Verify locally:
   ```sh
   blood check
   blood test
   ./scripts/build.sh
   ```
5. Open a PR, verify the diff is clean, and **self-merge once local tests pass** (`gh pr merge --squash --delete-branch`, or fast-forward merge to preserve a generic git author).
6. Install the built binary via **atomic rename** (never overwrite an active binary in place):
   ```sh
   cp ./build/lune-blood ~/.local/bin/lune-blood.tmp.$$ && mv -f ~/.local/bin/lune-blood.tmp.$$ ~/.local/bin/lune-blood
   ```

## Gap Ledger
Inspect recorded upstream fallbacks anytime with:
```sh
lune-blood fallback-stats   # or gaps, --json, --clear
```

## Public Repo OPSEC
This repository is **public**. Never commit personal names or personal emails, absolute local machine paths, credentials/secrets, or references to private repositories or private assets.
