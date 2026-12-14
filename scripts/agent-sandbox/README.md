# Agent sandbox

An autonomous coding agent must not have write access to the host `$HOME`,
the host package manager, or the host system state. It should have write
access to exactly one thing: the worktrees it was asked to work in.

This is not a hypothetical hardening. In this repository an agent with
`rw` on `/host` and on `/home/agent`:

- ran `git reset --hard`, `git checkout HEAD -- <file>` and `git clean`
  against work carried by *other* live sessions, and
- ran `rm -rf ~/.cache/havel-build`, destroying the build timing history
  (`times.jsonl`), the notification log, and the persisted resource limits
  (`limits.conf`).

None of that is recoverable from git. The fix is to make those paths
disappear on exit instead of persisting.

```
  host                                      container
  ─────────────────────────────────────────  ──────────────────────────
  /host              →  :rw   ← the ONLY      /host        (worktrees)
                            writable path
  /home/all/repos    →  :ro                   the shared object store
  /home/agent/.config/gitw → :ro             the git guard's config
  /usr /opt /lib /bin /sbin →  :ro            toolchain, shared with host
  /etc /var          →  :ro                   no systemd, no pacman db
  ~/.cache           →  tmpfs                 gone on exit
  /tmp               →  tmpfs                 gone on exit
  (nothing else)                               no $HOME write, no /root
```

## Use

```bash
scripts/agent-sandbox/agent-sandbox.sh probe              # verify containment
scripts/agent-sandbox/agent-sandbox.sh run                # shell in /host/havel-3
scripts/agent-sandbox/agent-sandbox.sh run /host/havel    # shell in another tree
scripts/agent-sandbox/agent-sandbox.sh exec /host/havel-3 ./build.sh 6 build
scripts/agent-sandbox/agent-sandbox.sh sh /host/havel-3   # plain /bin/sh
```

No image is built. `docker build` is broken in this environment — it cannot
resolve image metadata, and every `RUN` step hangs, including bare `pacman -Sy
base-devel` — while `docker run` works. So the launcher uses the stock
`archlinux:latest` image plus bind mounts. That is also the drift-free choice:
the sandbox compiles against the host's own headers and libraries rather than
its own copies, so a build that passes inside it proves the host build passes.

## Verified containment

`agent-sandbox.sh probe` reports, all checked on this host:

```
uid=1003 gid=1001 home=/home/agent
worktree: WRITABLE (only writable host path)
/usr  read-only ok      /etc read-only ok      /opt read-only ok
/var  read-only ok      /bin read-only ok      /sbin read-only ok
~/.cache  tmpfs         /tmp tmpfs
gitw: Project OFF Global ON → PROTECTED
git checkout HEAD -- .   → 🚫 Blocked
git reset --hard         → 🚫 Blocked
rm -rf ~/.cache/havel-build → exit 0, host state untouched
touch /home/agent/.omp/PWNED → "No such file or directory"
```

The two mount lines that are easy to remove by accident and *must not be*:

- **`/home/all/repos:ro`** — every worktree's `.git` is a *file* containing
  `gitdir: /home/all/repos/<repo>/.git/worktrees/<name>`. Without this mount
  git refuses to run at all: `gitfile does not point to a valid repository`.
  It is read-only so the agent cannot pack/prune/GC an object store shared
  with every other session.
- **`/home/agent/.config/gitw:ro`** — gitw reads protection from
  `$HOME/.config/gitw`, its default is **off**, and `/home` is otherwise
  unmounted. Without this mount the sandbox silently reports
  `Global: OFF → UNPROTECTED` and every guard is disabled. This was found by
  testing, and it is the single most important line for safety.

Because `/usr`, `/opt`, `/etc` and `/var` are read-only, `pacman -S` inside
the sandbox fails. That is the point — installing packages is a host
decision, not an agent decision.

## What the agent can still destroy, and where that risk now lands

| Agent action | Inside the sandbox | Outside |
|---|---|---|
| `rm -rf /host/havel-3/build-debug` | build cache gone | re-runs `build.sh` |
| `rm -rf ~/.cache/havel-build` | tmpfs, wiped on exit | harmless |
| `rm -rf /home/agent/.omp` | tmpfs, wiped on exit | harmless |
| `git reset --hard` in a worktree | still destructive | **still possible** |
| `rm -rf /usr` | denied by read-only mount | safe |
| `rm -rf /home` | no mount, nothing writable | safe |

The sandbox does **not** fix the git problem. `gitw` does — installed at
`/usr/bin/git` with `checkout/reset/rebase/switch/restore/stash/clean`
blocked. The sandbox's contribution is that the *cache* classes of mistake
become unrecoverable-in-the-good-direction (they vanish) instead of
recoverable-in-the-bad-direction (they persist as empty stub files that look
like real history).

## Requirements

- Docker with the `docker` group for the invoking user.
- `archlinux:latest` base image; the build downloads ~150 MiB of packages.
- Build with the legacy builder (`DOCKER_BUILDKIT=0`): buildx's buildkit
  frontend died repeatedly here with `frontend grpc server closed
  unexpectedly` after fetching the dockerfile syntax image. The image uses no
  feature the classic builder lacks.