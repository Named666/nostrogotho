# T1 — Merge topology & conflict inventory: `main`, `hot-reload`, `usockets`

- **Date:** 2026-11-18
- **Repo:** `C:\SAP\GitHub\nostrogotho` (Windows, git 2.48.1.windows.1)
- **Agent:** read-only git recon (no checkout/merge/commit/stash/reset/clean/delete; no builds/tests)
- **Requested names:** `main`, `hotreload`, `usockets`
- **Actual refs:** `main`, `hot-reload` (hyphenated), remote-only `origin` branch `usockets`

---

## 0. Executive summary (read this first)

1. **There is no local `usockets` branch and no local remote-tracking ref for it.** `git rev-parse usockets` and `git rev-parse origin/usockets` both fail with exit 128. `git ls-remote --heads origin` shows `refs/heads/usockets` at `167e35a381fc5958269e8429559dea36b2827293`, but that commit is **not present in the local object database** (`git cat-file -t 167e35a…` → exit 128). Therefore **an exact `git merge-tree` conflict inventory for any pair involving `usockets` cannot be produced with read-only local git**. This report supplies (a) remote-API topology, (b) exact changed-file sets from Git tree objects, and (c) a clearly-labelled overlap projection. It does **not** claim a merge-tree conflict count for `usockets`.
2. **There is no branch named `hotreload`.** The real branch is **`hot-reload`**. `git rev-parse hotreload` → `fatal: ambiguous argument 'hotreload': unknown revision or path not in the working tree`, exit 128.
3. **No merge/rebase/cherry-pick/revert is in progress.** `MERGE_HEAD`, `REBASE_HEAD`, `CHERRY_PICK_HEAD`, `REVERT_HEAD`, `MERGE_MSG`, `.git/rebase-merge/`, `.git/rebase-apply/`, `.git/sequencer/` are all absent. `git diff --name-only --diff-filter=U` is empty and `.git/index.lock` is absent.
4. **The working tree is dirty on `hot-reload`:** 6 tracked files modified, 13 untracked entries, 0 staged changes.
5. **`main` is a direct ancestor of both feature branches:** merge-base is the `main` tip `cd3dbbf` for `main↔hot-reload` and (per remote compare) for `main↔usockets` / `hot-reload↔usockets`. Consequently `main↔hot-reload` is a verified no-op merge (0 conflicts), and `main↔usockets` is topologically a fast-forward (projected 0 conflicts). The only real integration is **`hot-reload↔usockets`**, which is diverged.
6. **Projected `hot-reload↔usockets` overlap: 48 paths.** Of these, 17 are delete/modify (conflict-class by default merge semantics), 26 are modify/modify (textual-conflict candidates), and 5 are delete/delete (clean). Exact conflict paths/count require fetching `usockets` and running `git merge-tree`.
7. **Merge-into-current-worktree hazard:** `.gitignore`, `README.md`, and `thirdparty/mongoose` are dirty **and** changed by `usockets`. Git would refuse or clobber local work. Commit/stash before any integration.

---

## 1. Current repository state

### 1.1 `git status --porcelain=v1 -b` (run exactly once, near start)

```text
## hot-reload...origin/hot-reload [ahead 5]
 M .gitignore
 M README.md
 M src_build/nob_common.h
 M tests/README.md
 M tests/test_nip28.js
 M thirdparty/mongoose
?? .context/
?? BENCH_RESULTS.md
?? EVENT_CACHE_PLAN.md
?? IMPLEMENTATION_PLAN.md
?? INDEX.md
?? REALTIME_DB_PLAN.md
?? learnings.md
?? specs/
?? tasks.md
?? test_stdout_19499231011600.txt
?? test_stdout_696143016274600.txt
?? test_stdout_696760660761400.txt
?? test_stdout_698564826586000.txt
```

- Current branch: **`hot-reload`**, upstream `origin/hot-reload`, **ahead 5**, behind 0.
- Dirty tracked files: **6**.
- Untracked entries: **13** (4 are `test_stdout_*.txt`, plus `.context/`, `specs/`, and 7 root markdown/plan files).
- Staged changes: none (`git diff --cached --stat` produced no output).

### 1.2 In-progress operation probes

| Probe | Result | Exit |
|---|---|---|
| `git rev-parse -q --verify MERGE_HEAD` | no output | 1 |
| `git rev-parse -q --verify REBASE_HEAD` | no output | 1 |
| `git rev-parse -q --verify CHERRY_PICK_HEAD` | no output | 1 |
| `git diff --name-only --diff-filter=U` | empty | 0 |
| `.git/REVERT_HEAD`, `.git/MERGE_MSG`, `.git/index.lock`, `.git/BISECT_LOG` | absent | — |
| `.git/rebase-merge/`, `.git/rebase-apply/`, `.git/sequencer/` | absent | — |

**No conflicted merge exists in the working tree.** The tree is dirty, but not conflicted.

### 1.3 Stash and worktrees

```text
$ git stash list
stash@{0}: On master: temp-verify

$ git worktree list
C:/SAP/GitHub/nostrogotho  4386094 [hot-reload]
```

- One stash, `4d58cdc`, dated 2026-09-26 20:20:17 -0500, message `On master: temp-verify`,
  `git stash show --stat` reports **31 files changed, 2988 insertions(+), 1525 deletions(-)**.
  The stash was created when a branch named `master` existed; no `master` branch exists now. The stash was **not** applied.
- One worktree only, at the repo root, checked out on `hot-reload` at `4386094`. No leftover worktrees.

### 1.4 Dirty tracked-file magnitude

```text
$ git diff --stat
 .gitignore             |   6 +--
 README.md              |  12 ++++--
 src_build/nob_common.h | 104 +++++++++++++++++--------------------------------
 tests/README.md        |  20 ++++++++--
 tests/test_nip28.js    |   1 -
 thirdparty/mongoose    |   0
 6 files changed, 62 insertions(+), 81 deletions(-)
```

```text
$ git diff --raw
:100644 100644 45fdeda 0000000 M	.gitignore
:100644 100644 3be9b5b 0000000 M	README.md
:100644 100644 d3b50e2 0000000 M	src_build/nob_common.h
:100644 100644 0807032 0000000 M	tests/README.md
:100644 100644 deaec60 0000000 M	tests/test_nip28.js
:160000 160000 140fa6c 140fa6c M	thirdparty/mongoose
```

`thirdparty/mongoose` is a **gitlink (mode 160000)** whose recorded SHA is unchanged (`140fa6c`), yet it is marked modified: the nested repo is dirty. The nested `HEAD` is also `140fa6cebf412ac898327139e21909572d0ead95`; `thirdparty/mongoose/.git` is a directory. There is **no `.gitmodules` at all**, so `git submodule status` fails:

```text
$ git submodule status
fatal: no submodule mapping found in .gitmodules for path 'thirdparty/mongoose'
exit=1
```

---

## 2. Branches, remotes, tags

### 2.1 `git branch -avv`

```text
* hot-reload                4386094 [origin/hot-reload: ahead 5] i forgot
  main                      cd3dbbf [origin/main] Plugin system refactor with examples & documentation
  remotes/origin/HEAD       -> origin/main
  remotes/origin/hot-reload fda3c00 Just trust me bro
  remotes/origin/main       cd3dbbf Plugin system refactor with examples & documentation
```

`usockets` does not appear because it has never been fetched; there is no `refs/remotes/origin/usockets`.

### 2.2 Remotes and remote advertisement

```text
$ git remote -v
origin  https://github.com/Named666/nostrogotho.git (fetch)
origin  https://github.com/Named666/nostrogotho.git (push)

$ git ls-remote --heads origin
fda3c007ccc81de952c84fbd8f48bbbffc092776  refs/heads/hot-reload
cd3dbbfcbdb09ba40461d81d3afc06a72c6f604a  refs/heads/main
167e35a381fc5958269e8429559dea36b2827293  refs/heads/usockets
```

### 2.3 Branch/ref table

| Ref | SHA | Tracking / status | Tip date | Tip subject |
|---|---|---|---|---|
| `main` | `cd3dbbfcbdb09ba40461d81d3afc06a72c6f604a` | `origin/main`, 0 ahead / 0 behind | 2026-09-23 07:38:17 -0500 | Plugin system refactor with examples & documentation |
| `hot-reload` | `4386094768c8d2757be2736fa1e84523e190b6c4` | `origin/hot-reload`, **ahead 5** / behind 0 | 2026-11-17 08:48:00 -0600 | `i forgot` |
| `origin/hot-reload` | `fda3c007ccc81de952c84fbd8f48bbbffc092776` | remote-tracking | 2026-10-02 19:29:22 -0500 | Just trust me bro |
| `origin/main` | `cd3dbbf…` (same as `main`) | remote-tracking | 2026-09-23 07:38:17 -0500 | same as `main` |
| `origin` `HEAD` | `cd3dbbf…` | → `origin/main` | — | — |
| `origin` `usockets` | `167e35a381fc5958269e8429559dea36b2827293` | **not fetched; no local ref/object** | 2026-11-14 17:27:08Z (API) | `build: stop compiling uSockets udp.c …` (truncated) |

### 2.4 Tags

None. `git tag --list` is empty and `git ls-remote --tags origin` returns nothing.

### 2.5 Name resolution / ambiguity

| Name | Resolves? | Evidence |
|---|---|---|
| `main` | yes → `cd3dbbfcbdb09ba40461d81d3afc06a72c6f604a` | `git rev-parse --verify main^{commit}` exit 0 |
| `hot-reload` | yes → `4386094768c8d2757be2736fa1e84523e190b6c4` | exit 0 |
| `hotreload` | **no** | `fatal: ambiguous argument 'hotreload': unknown revision or path not in the working tree`, exit 128 |
| `usockets` | **no locally** | `git rev-parse --verify usockets^{commit}` → `fatal: Needed a single revision`, exit 128 |
| `origin/usockets` | **no locally** | same fatal, exit 128 |
| `master` | no branch; only in stash message | `git branch -a` shows no `master` |

No tags exist, so there is no tag/branch name collision. The only naming ambiguity is the mismatch between the assignment (`hotreload`) and the ref (`hot-reload`), plus `usockets` being remote-only.

---

## 3. Merge topology

### 3.1 Merge base and ancestry

```text
$ git merge-base main hot-reload
cd3dbbfcbdb09ba40461d81d3afc06a72c6f604a

$ git merge-base --is-ancestor main hot-reload
exit=0

$ git merge-base --is-ancestor hot-reload main
exit=1

$ git merge-base --is-ancestor main origin/hot-reload
exit=0
```

For `usockets`, local ancestry tests are impossible (object absent). Remote compare reports `behind_by = 0` with `merge_base_commit = cd3dbbf…`, which is exactly the `main` tip:

```text
GET /repos/Named666/nostrogotho/compare/main...usockets
status=ahead ahead=117 behind=0 total=117
base=cd3dbbfcbdb09ba40461d81d3afc06a72c6f604a base_date=2026-09-23T12:38:17Z
```

Therefore: **`main` is an ancestor of `usockets` (remote evidence) and of `hot-reload` (local evidence).** `main` contains **zero** commits that are not already in either feature branch.

### 3.2 Ahead/behind table

`git rev-list --left-right --count A...B` semantics: left = commits only in A, right = commits only in B.

| Pair | Left-only | Right-only | Merge base | Relation |
|---|---:|---:|---|---|
| `main...hot-reload` | 0 | 18 | `cd3dbbf…` (= `main` tip) | `main` ancestor; merging `main` into `hot-reload` is a no-op |
| `hot-reload...main` | 18 | 0 | same | reverse view |
| `main...usockets` (remote API) | 0 | 117 | `cd3dbbf…` (= `main` tip) | `main` ancestor; topological fast-forward |
| `hot-reload...usockets` | 18 | 117 | `cd3dbbf…` | **diverged** (local hot-reload vs remote usockets) |
| `origin/hot-reload...usockets` (remote API) | 13 | 117 | `cd3dbbf…` | diverged |
| `hot-reload...origin/hot-reload` | 5 | 0 | `fda3c00…` | local is 5 ahead of its upstream |

Exact local counts:

```text
$ git rev-list --left-right --count main...hot-reload
0       18
$ git rev-list --left-right --count hot-reload...main
18      0
$ git rev-list --left-right --count hot-reload...origin/hot-reload
5       0
```

### 3.3 Commit counts and date ranges

| Ref | Total commits | Feature commits since `main` | Feature date range | Whole-history range |
|---|---:|---:|---|---|
| `main` | 16 | 0 (is base) | — | 2026-09-01 08:21:38 +0000 (`29188e4 Initial commit`) → 2026-09-23 07:38:17 -0500 |
| `hot-reload` | 34 | 18 | 2026-09-23 19:43:43 -0500 (`4fc72d0`) → 2026-11-17 08:48:00 -0600 (`4386094`) | 2026-09-01 → 2026-11-17 |
| `origin/hot-reload` | 29 | 13 | 2026-09-24T00:43:43Z → 2026-10-03T00:29:22Z (API) | 2026-09-01 → 2026-10-02 |
| `usockets` | 133 (16 + 117) | 117 | 2026-11-07T12:13:54Z → 2026-11-14T17:27:08Z (API) | 2026-09-01 → 2026-11-14 |

`hot-reload` history is linear: `git rev-list --merges --count main..hot-reload` = **0**.

---

## 4. Conflict inventory per pair

### 4.1 `main ↔ hot-reload` — VERIFIED CLEAN (exit 0)

```text
$ git merge-tree --write-tree --name-only main hot-reload
71ff20e4d8f75f5b5ad7cd8376e2b39d70f11d01
exit=0

$ git merge-tree --write-tree --name-only hot-reload main
71ff20e4d8f75f5b5ad7cd8376e2b39d70f11d01
exit=0

$ git merge-tree --write-tree --name-only hot-reload origin/hot-reload
71ff20e4d8f75f5b5ad7cd8376e2b39d70f11d01
exit=0
```

- No conflicted paths were printed.
- The resulting tree **equals `hot-reload^{tree}`** (`71ff20e4d8f75f5b5ad7cd8376e2b39d70f11d01`), which is expected because `main` is an ancestor. The merge is a no-op; `git merge main` on `hot-reload` would report “Already up to date.”
- Reverse direction (`main` ← `hot-reload`) is a fast-forward, also 0 conflicts.
- Note: `git merge-tree --write-tree` writes tree/blob objects into `.git/objects`; it does not touch the working tree, index, or refs.

### 4.2 `main ↔ usockets` — NOT RUNNABLE LOCALLY; PROJECTED 0 CONFLICTS

- Exact command (`git merge-tree --write-tree --name-only main usockets`) **cannot run**: `usockets` and its objects are absent (`git cat-file -t 167e35a…` exit 128).
- Topology says `main` is an ancestor: `behind = 0`, merge-base = `main` tip. A merge of `main` into `usockets` is therefore a no-op, and `usockets` into `main` is a fast-forward. **Projected conflicts: 0.**
- Scope of the fast-forward (remote compare, exactly 300 changed files): **247 added, 41 modified, 12 removed; +14610 / −3520 lines.**

### 4.3 `hot-reload ↔ usockets` — NOT RUNNABLE LOCALLY; PROJECTED OVERLAP 48 PATHS

Exact merge-tree is blocked by the missing `usockets` objects. The projection was computed without touching the repo:

1. `usockets` changed-file set vs `main`: exact recursive Git-tree diff (`GET …/git/trees/main?recursive=1`, `GET …/git/trees/usockets?recursive=1`; both `truncated=false`) → **300 paths** (247 A, 41 M, 12 D), matching the compare API’s 300-file count.
2. `hot-reload` changed-file set vs `main`: local `git diff --name-status main...hot-reload` → **152 paths** (95 A, 32 M, 25 D).
3. Intersection → **48 paths**.

Classification (merge semantics, before rename detection):

| Class | Count | Meaning | Expected merge behaviour |
|---|---:|---|---|
| D/M | 4 | deleted by usockets, modified by hot-reload | delete/modify conflict-class |
| M/D | 13 | modified by usockets, deleted by hot-reload | delete/modify conflict-class |
| M/M | 26 | modified by both | textual-conflict candidates; may auto-merge if hunks do not overlap |
| DD | 5 | deleted by both | clean (both-delete) |

**Projected conflict-class lower bound: 17** delete/modify paths. **Upper bound if every M/M collides: 43.** Exact count is **not derivable** without the objects. Rename detection (merge-ort default) could reclassify some delete/modify pairs; no rename analysis was performed.

#### 4.3.1 Delete/modify paths (17)

| Path | Class | usockets ± | hot-reload ± |
|---|---|---:|---:|
| `src/storage.c` | D/M | +0 / −1374 | +1616 / −905 |
| `src/nips/nip26.c` | D/M | +0 / −98 | +224 / −16 |
| `src/nips/nip26.h` | D/M | +0 / −57 | +25 / −44 |
| `src/nips/nip67.c` | D/M | +0 / −54 | +37 / −30 |
| `docs/creating_nip_plugin.md` | M/D | +1 / −1 | +0 / −239 |
| `INDEX.md` | M/D | +7 / −9 | +0 / −360 |
| `NOSTR_COMPATABILITY.md` | M/D | +8 / −13 | +0 / −227 |
| `QUICKSTART.md` | M/D | +5 / −7 | +0 / −343 |
| `src/nips/nip_event.c` | M/D | +51 / −18 | +0 / −37 |
| `src/nips/nip_event.h` | M/D | +10 / −2 | +0 / −13 |
| `src/nips/nip_plugin.c` | M/D | +24 / −11 | +0 / −93 |
| `src/nips/nip_plugin.h` | M/D | +38 / −16 | +0 / −169 |
| `src/nips/nip01.h` | M/D | +24 / −73 | +0 / −155 |
| `src/nips/nip11.h` | M/D | +5 / −16 | +0 / −34 |
| `src/nips/nip45.h` | M/D | +7 / −1 | +0 / −40 |
| `src/server.h` | M/D | +12 / −0 | +0 / −21 |
| `test_nip13.py` | M/D | +0 / −0 | +0 / −142 |

`+0 / −0` entries are reported by the GitHub compare API with no line deltas (binary/mode/line-ending-only change); the path status is still modified/removed.

#### 4.3.2 Modify/modify candidates (26)

| Path | usockets ± | hot-reload ± |
|---|---:|---:|
| `.gitignore` | +4 / −1 | +9 / −1 |
| `README.md` | +37 / −23 | +132 / −59 |
| `src/crypto.c` | +228 / −189 | +422 / −312 |
| `src/crypto.h` | +37 / −32 | +116 / −0 |
| `src/json_util.c` | +358 / −306 | +622 / −82 |
| `src/json_util.h` | +62 / −27 | +95 / −18 |
| `src/main.c` | +125 / −11 | +302 / −45 |
| `src/nips/nip_template.c` | +19 / −20 | +178 / −149 |
| `src/nips/nip01.c` | +59 / −42 | +150 / −229 |
| `src/nips/nip09.c` | +43 / −31 | +213 / −152 |
| `src/nips/nip11.c` | +92 / −112 | +87 / −66 |
| `src/nips/nip13.c` | +8 / −16 | +86 / −62 |
| `src/nips/nip17.c` | +60 / −16 | +275 / −48 |
| `src/nips/nip40.c` | +25 / −29 | +111 / −84 |
| `src/nips/nip42.c` | +101 / −52 | +671 / −140 |
| `src/nips/nip42.h` | +15 / −8 | +25 / −13 |
| `src/nips/nip45.c` | +47 / −8 | +35 / −25 |
| `src/nips/nip62.c` | +6 / −8 | +151 / −41 |
| `src/nostrogotho.c` | +196 / −60 | +142 / −120 |
| `src/nostrogotho.h` | +44 / −18 | +60 / −62 |
| `src/storage.h` | +149 / −28 | +331 / −100 |
| `src_build/nob_linux.c` | +0 / −0 | +15 / −60 |
| `src_build/nob_win.c` | +0 / −0 | +15 / −60 |
| `tests/test_crypto.c` | +0 / −0 | +558 / −45 |
| `tests/test_json_util.c` | +0 / −0 | +71 / −33 |
| `tests/test_storage.c` | +0 / −0 | +749 / −54 |

#### 4.3.3 Both-deleted paths (5, clean)

| Path | usockets ± | hot-reload ± |
|---|---:|---:|
| `src/nips/nip13.h` | +0 / −7 | +0 / −7 |
| `src/nips/nip67.h` | +0 / −75 | +0 / −75 |
| `src/server.c` | +0 / −515 | +0 / −515 |
| `src_build/nob_configed.c` | +0 / −96 | +0 / −96 |
| `test_ws2.py` | +0 / −0 | +0 / −36 |

---

## 5. Diffstat vs merge-base

### 5.1 Per-branch summary (`git diff --stat <base>...<branch>`)

| Branch | Base | Files | Insertions | Deletions | A / M / D |
|---|---|---:|---:|---:|---|
| `main` | `cd3dbbf` (itself) | 0 | 0 | 0 | 0 / 0 / 0 |
| `hot-reload` | `cd3dbbf` | 152 | 37,064 | 5,835 | 95 / 32 / 25 |
| `usockets` (remote API) | `cd3dbbf` | 300 | 14,610 | 3,520 | 247 / 41 / 12 |

### 5.2 `hot-reload` dirstat (`git diff --dirstat=files,0 cd3dbbf...hot-reload`)

```text
   5.2% docs/
  28.2% src/nips/
   5.2% src/protocol/
   5.2% src/relay/
   4.6% src/runtime/
   1.3% src/subscriptions/
   1.3% src/transport/
  15.7% src/
   2.6% src_build/
  23.0% tests/
```

Top churn: `src/storage.c` (+1616/−905), `src/relay/relay.c` (+2016 new), `src/subscriptions/subscription_manager.c` (+1317 new), `tests/test_bench.js` (+1090 new), `tests/test_runtime.c` (+1014 new), `src/nips/nip42.c` (+671/−140).

### 5.3 `usockets` area distribution (300 files vs `main`)

| Area | Files | Share |
|---|---:|---:|
| `thirdparty/` | 156 | 52.0% |
| `src/` | 83 | 27.7% |
| `tests/` | 22 | 7.3% |
| `tools/` | 19 | 6.3% |
| root files | 16 | 5.3% |
| `src_build/` | 3 | 1.0% |
| `docs/` | 1 | 0.3% |

`thirdparty/` breakdown: **128** `thirdparty/secp256k1/*`, **24** `thirdparty/usockets/*`, 2 `thirdparty/sqlite3.*`, 1 `thirdparty/VENDOR.md`, plus removal of the top-level `thirdparty/mongoose` gitlink (the `usockets` tree has no leaf entry at `thirdparty/mongoose`).

Top churn: `src/storage.c` removed (−1374), `src/memidx.c` (+1321 new), `src/relay_core.c` (+991 new), `src/storage_sqlite.c` (+764 new), `src/storage_write.c` (+727 new), `src/nips/nip29.c` (+700 new), `src/json_util.c` (+358/−306), `SCALING.md` (+543 new), `src/storage_read.c` (+525 new), `src/server.c` removed (−515).

---

## 6. Overlap analysis

### 6.1 `usockets ∩ hot-reload` (48 paths)

The full classified list is in §4.3.1–§4.3.3 (17 D/M or M/D, 26 M/M, 5 DD).

Top 10 by combined churn:

| Rank | Path | Class | Combined churn |
|---:|---|---|---:|
| 1 | `src/storage.c` | D/M | 3,895 |
| 2 | `src/json_util.c` | M/M | 1,368 |
| 3 | `src/crypto.c` | M/M | 1,151 |
| 4 | `src/server.c` | DD (clean) | 1,030 |
| 5 | `src/nips/nip42.c` | M/M | 964 |
| 6 | `tests/test_storage.c` | M/M | 803 |
| 7 | `src/storage.h` | M/M | 608 |
| 8 | `tests/test_crypto.c` | M/M | 603 |
| 9 | `src/nostrogotho.c` | M/M | 518 |
| 10 | `src/main.c` | M/M | 483 |

### 6.2 `usockets ∩ main` and `hot-reload ∩ main`

Both are **0 paths**. Because `main` is an ancestor, its changed-file set relative to the common merge-base is empty. There is no overlap to report for these pairs. (The `main` tree itself has 70 non-tree entries; all are already contained in the feature branches.)

### 6.3 Dirty working-tree ∩ `usockets` change set (merge-refusal risk)

| Dirty path | Dirty status | In `usockets` diff? |
|---|---|---|
| `.gitignore` | modified | **yes, modified** (`+4/−1`) |
| `README.md` | modified | **yes, modified** (`+37/−23`) |
| `thirdparty/mongoose` | modified gitlink (nested repo dirty; same SHA) | **yes, removed** |
| `src_build/nob_common.h` | modified | no |
| `tests/README.md` | modified | no |
| `tests/test_nip28.js` | modified | no |

A merge that touches `.gitignore`, `README.md`, or `thirdparty/mongoose` while they are dirty will be refused by git (“Your local changes … would be overwritten”) or would require those changes to be committed/stashed first. This is independent of the conflict projection.

---

## 7. `.git` state hazards and configuration

| Hazard | Evidence | Impact |
|---|---|---|
| **Missing refs / name mismatch** | no local `usockets`, no `origin/usockets`; no `hotreload` (actual `hot-reload`); `git cat-file -t 167e35a…` exit 128 | Exact usockets conflict analysis impossible until fetched; scripts using the assignment names will fail |
| **Dirty tree** | 6 tracked modified, 13 untracked, 0 staged; `MERGE_HEAD`/`REBASE_HEAD`/`CHERRY_PICK_HEAD` absent | Merge into current worktree unsafe/refused; `.gitignore`, `README.md`, `thirdparty/mongoose` overlap the usockets diff |
| **Gitlink without `.gitmodules`** | `thirdparty/mongoose` mode 160000; no `.gitmodules`; `git submodule status` → `fatal: no submodule mapping found…`, exit 1 | Fresh clones cannot initialize it; usockets **removes** the gitlink and vendors `thirdparty/secp256k1`, `thirdparty/usockets`, `thirdparty/sqlite3` instead |
| **Nested mongoose repo dirty** | nested `HEAD` = gitlink SHA `140fa6c…`; parent reports `M`; nested `.git` is a directory | Parent diff shows a gitlink modification even though the recorded SHA is unchanged |
| **CRLF / EOL** | no `.gitattributes`; `core.autocrlf=true` in `C:/Program Files/Git/etc/gitconfig`, **`false` in `.git/config`**; `core.eol` unset; `git ls-files --eol` = **72 `i/lf w/lf`, 58 `i/lf w/crlf`, 1 `i/lf w/mixed`, 3 `i/ w/`** | 58 files have LF in the index but CRLF in the worktree; renormalization or checkout can create spurious diffs/conflicts during a 300-file merge |
| **LFS configured but inert** | global `filter.lfs.clean/smudge/process`, `filter.lfs.required=true`; **no `.gitattributes`** | No paths are LFS-managed; low risk, but `git lfs` filters are active if attributes are added later |
| **Interrupted fetch garbage** | `git count-objects -v` → `warning: garbage found: .git/objects/pack/tmp_pack_oRkZWv`, `garbage: 1`, `size-garbage: 1511` | Leftover temp pack; do not run destructive `gc`/`prune` while another agent may be fetching |
| **Stale stash** | `stash@{0}` is `On master: temp-verify`, 31 files, +2988/−1525; no `master` branch | May not apply cleanly; not relevant to the merge unless used |
| **Case-insensitive filesystem** | `core.ignorecase=true` | Path-case collisions are possible when adding 300 files on Windows; none detected in this inventory |
| **Agent checkpoint refs** | 18 `refs/agents/*` + 2 `refs/codex/*`; `git log --all` includes unrelated checkpoint commits | No merge impact; avoid `--all` for topology analysis |
| **No tags** | local and remote tag lists empty | No tag/branch ambiguity |
| **Remote compare API cap** | GitHub compare returns max 300 files | Mitigated: recursive tree diff independently confirmed exactly **300** changed paths (`truncated=false`), so the count is complete, not truncated |

---

## 8. Exact commands used and failures/substitutions

### 8.1 Local git (read-only)

```text
git status --porcelain=v1 -b                                  # once, near start
git rev-parse -q --verify MERGE_HEAD
git rev-parse -q --verify REBASE_HEAD
git rev-parse -q --verify CHERRY_PICK_HEAD
git diff --name-only --diff-filter=U
git stash list
git worktree list
git branch -avv
git remote -v
git tag --list --format="%(refname:short) %(objectname:short) %(creatordate:iso8601)"
git ls-remote --heads origin
git ls-remote --tags origin
git for-each-ref --format="%(refname) %(objectname:short) %(committerdate:iso8601) %(subject)"
git merge-base main hot-reload
git merge-base --is-ancestor main hot-reload
git merge-base --is-ancestor hot-reload main
git merge-base --is-ancestor main origin/hot-reload
git merge-base --is-ancestor origin/hot-reload hot-reload
git rev-list --left-right --count main...hot-reload
git rev-list --left-right --count hot-reload...main
git rev-list --left-right --count hot-reload...origin/hot-reload
git rev-list --count main
git rev-list --count hot-reload
git rev-list --merges --count main..hot-reload
git log --graph --oneline --decorate --format="%h %ad %d %s" main hot-reload origin/hot-reload -25
git log --oneline --reverse main..hot-reload
git log --oneline --reverse origin/hot-reload..hot-reload
git merge-tree --write-tree --name-only main hot-reload
git merge-tree --write-tree --name-only hot-reload main
git merge-tree --write-tree --name-only hot-reload origin/hot-reload
git diff --stat cd3dbbf...hot-reload
git diff --numstat cd3dbbf...hot-reload
git diff --dirstat=files,0 cd3dbbf...hot-reload
git diff --name-status main...hot-reload
git diff --stat
git diff --raw
git diff --cached --stat
git ls-files --eol
git ls-files -s thirdparty/mongoose
git ls-tree HEAD thirdparty/mongoose
git -C thirdparty/mongoose rev-parse HEAD
git submodule status
git cat-file -t 167e35a381fc5958269e8429559dea36b2827293
git fsck --unreachable --no-reflogs
git count-objects -v
git config --show-origin --get core.autocrlf
git config --show-origin --get filter.lfs.clean
git config --show-origin --get filter.lfs.required
git config --get-regexp "^branch\."
git config --get-regexp "filter.lfs"
git config --get core.ignorecase
git config --get core.repositoryformatversion
git rev-parse --verify "<ref>^{commit}"                       # per-ref substitute
git rev-parse "<ref>^{tree}"
```

`git merge-tree --write-tree` writes objects into `.git/objects` (trees/blobs) but does not modify the working tree, index, or any ref. No checkout/merge/commit/stash/reset/clean/fetch was run.

### 8.2 Failures and substitutions

| Attempt | Failure | Substitute |
|---|---|---|
| `git rev-parse --symbolic-full-name main hotreload hot-reload usockets` | `fatal: ambiguous argument 'hotreload': unknown revision or path not in the working tree`, exit 128 | Resolved each ref individually with `git rev-parse --verify "<ref>^{commit}"`; confirmed `hotreload` and `usockets` absent |
| `git cat-file -t 167e35a381fc5958269e8429559dea36b2827293` | `fatal: git cat-file: could not get object info`, exit 128 | Remote metadata only: `git ls-remote`, GitHub commits/compare/tree APIs |
| `git submodule status` | `fatal: no submodule mapping found in .gitmodules for path 'thirdparty/mongoose'`, exit 1 | Inspected `git ls-tree` / `git ls-files -s` / nested `git -C thirdparty/mongoose rev-parse HEAD` |
| `git diff --shortstat main...hot-reload` | printed no visible output under PowerShell | Used the totals already printed by `git diff --stat` (152 files, +37064/−5835) |
| `git merge-tree … usockets` | Not attempted: `usockets` object absent locally | Remote tree diff + overlap projection (§4.3); exact merge-tree deferred until fetch |
| GitHub compare 300-file cap | API returns exactly 300 files, ambiguous with cap | Recursive tree diff (`truncated=false`) independently produced 247 A + 41 M + 12 D = 300 |
| `git rev-parse -q --verify` probes | exit 1 with no SHA is the expected “not in progress” result | Reported as absent, not as command failure |

### 8.3 Read-only remote API calls (substitute for missing objects)

```text
GET https://api.github.com/repos/Named666/nostrogotho/commits/usockets
GET https://api.github.com/repos/Named666/nostrogotho/compare/main...usockets
GET https://api.github.com/repos/Named666/nostrogotho/compare/hot-reload...usockets
GET https://api.github.com/repos/Named666/nostrogotho/compare/usockets...hot-reload
GET https://api.github.com/repos/Named666/nostrogotho/git/trees/main?recursive=1
GET https://api.github.com/repos/Named666/nostrogotho/git/trees/usockets?recursive=1
GET https://api.github.com/repos/Named666/nostrogotho/pulls?head=Named666:usockets&state=all
```

These are HTTP GETs only; they write nothing locally. All values sourced from them are labelled “remote API” above. No open PR exists for `usockets` (`PR_COUNT=0`), so there is no GitHub-computed `mergeable` flag to cross-check.

---

## 9. What is required before an exact usockets conflict inventory

The missing ingredient is the `usockets` commit/objects. A fetch would modify `.git` (objects, `FETCH_HEAD`, and a remote-tracking ref), which was explicitly out of scope here. When authorised and after coordinating with the concurrent git reader:

```text
git fetch origin refs/heads/usockets:refs/remotes/origin/usockets
git merge-tree --write-tree --name-only hot-reload origin/usockets
git merge-tree --write-tree --name-only main origin/usockets
git merge-base --is-ancestor main origin/usockets
git rev-list --left-right --count hot-reload...origin/usockets
```

Before any actual merge, resolve the dirty-tree overlap (`.gitignore`, `README.md`, `thirdparty/mongoose`) and decide how to handle the `thirdparty/mongoose` gitlink removal vs the local nested repo. Do not run `git gc`/`prune` while `.git/objects/pack/tmp_pack_oRkZWv` exists.

---

## Appendix A — `usockets` tip metadata (remote API)

```text
SHA:     167e35a381fc5958269e8429559dea36b2827293
Date:    2026-11-14T17:27:08Z
Parents: eb33a861ec2941180b4d2cde06eb65596fa84e11
Subject: build: stop compiling uSockets udp.c (the relay and tools use no UDP;
         build/main and ngws_bench_server link without it, no udp symbols).
         Vendored file kept; the Windows target (src_build/nob_win.c) builds no sources
```

`usockets` vs `main`: 117 commits, 300 files, +14,610 / −3,520, merge-base `cd3dbbf` (= `main` tip).

## Appendix B — Local `hot-reload` tip metadata

```text
SHA:     4386094768c8d2757be2736fa1e84523e190b6c4
Date:    2026-11-17 08:48:00 -0600
Subject: i forgot
Tree:    71ff20e4d8f75f5b5ad7cd8376e2b39d70f11d01
```

Local 5 commits not on `origin/hot-reload`:

```text
45c46c3 2026-10-20 14:57:49 -0500 Refactoring.
10f024b 2026-10-20 14:59:38 -0500 Tests.
cf5c370 2026-10-21 10:45:41 -0500 Smol refactor.
24ceab3 2026-11-10 14:43:30 -0600 stuff
4386094 2026-11-17 08:48:00 -0600 i forgot
```
