#!/usr/bin/env bash
# Run an autonomous coding agent inside a container where the host filesystem
# is read-only except the agent's worktrees and a tmpfs state dir.
#
#   agent-sandbox.sh run  [worktree]   # interactive shell (default /host/havel-3)
#   agent-sandbox.sh exec <worktree> <cmd...>
#
# Why the mounts are what they are:
#
#   /host             read-write  the checked-out worktrees. This is the only
#                                host path the agent can modify.
#   /usr /opt /lib .. read-only   toolchain. Read-only means a package manager
#                                inside the sandbox cannot poison the toolchain
#                                the host build uses - and the sandbox compiles
#                                against the SAME headers/libs as the host, so
#                                build results are comparable.
#   /etc /var         read-only   no passwd rewriting, no systemd units.
#   /home/agent/.cache  tmpfs      ephemeral. Every "clear the cache" reflex
#                                the agent has becomes harmless.
#   /tmp               tmpfs      gone on exit.
#
# No image is built: `docker build` is broken in this environment (it cannot
# reach image metadata, and every RUN step hangs), while `docker run` works
# and the stock archlinux image already carries a usable /bin/sh. The run
# script therefore uses the stock image plus a bind-mounted toolchain, which
# is also the drift-free choice: the sandbox compiles against the host's own
# headers and libraries rather than its own copies.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# Host uid/gid that owns the worktrees. Files created inside the sandbox must
# be owned by the same ids outside it, or the host agent can no longer edit its
# own output.
AGENT_UID="$(id -u)"
AGENT_GID="$(id -g)"

DOCKER_BIN="$(command -v docker || true)"
[ -n "$DOCKER_BIN" ] || { echo "docker not on PATH" >&2; exit 1; }

IMAGE=archlinux:latest
cmd="${1:-run}"; shift || true

# Everything the sandbox may write to, in one place. Read-only mounts are what
# make this a sandbox rather than a chroot.
run_args=(
  --user "$AGENT_UID:$AGENT_GID"

  # /host is READ-ONLY. Only the worktree chosen at run time is writable, via
  # the more specific mount below (a later, more specific destination wins in
  # Docker). Mounting /host:rw would hand the agent every sibling worktree -
  # /host/havel, /host/havel-2 - which belong to other live sessions, and
  # overwriting those is exactly the cross-session loss this contains.
  -v /host:/host:ro

  -v /usr:/usr:ro
  -v /lib:/lib:ro
  -v /lib64:/lib64:ro
  -v /bin:/bin:ro
  -v /sbin:/sbin:ro
  -v /etc:/etc:ro
  -v /opt:/opt:ro
  -v /var:/var:ro

  --mount type=tmpfs,destination=/home/agent/.cache,tmpfs-mode=01777
  --mount type=tmpfs,destination=/tmp,tmpfs-mode=01777

  # gitw (the git guard installed at /usr/bin/git) reads its protection state
  # from $HOME/.config/gitw. HOME is /home/agent inside the sandbox and /home
  # is deliberately NOT mounted, so without this mount gitw sees no config and
  # its default is OFF - silently disabling every guard. Read-only, because
  # the agent must not be able to turn the guard on or off from inside.
  -v /home/agent/.config/gitw:/home/agent/.config/gitw:ro

  # The worktrees' .git files point OUTSIDE /host, at
  # /home/all/repos/<repo>/.git/worktrees/<name>. Without this mount git
  # refuses to run at all ("gitfile does not point to a valid repository").
  # Read-only: the object database is shared with the host and every other
  # session, so the agent must not pack, prune or GC it. Write access to a
  # shared object store from a sandbox would let one session corrupt the
  # history every other session depends on.
  -v /home/all/repos:/home/all/repos:ro

  # A worktree can outgrow the default /dev/shm; build dirs do.
  --shm-size=1g

  # Network: the agent needs git fetch, mirrors and man pages.
  --network bridge

  --hostname sandbox
  -e HOME=/home/agent
  -e TERM="${TERM:-xterm}"
  -e LANG=C.UTF-8
  -e COLUMNS=200
)

# Write scope: exactly one worktree. Docker applies the MOST SPECIFIC mount
# destination last, so this :rw entry overrides the /host:ro above for that
# single subtree. Everything else under /host stays read-only, including every
# sibling worktree belonging to another live session.
mount_worktree() {
  printf '%s\n' "-v" "$1:$1:rw"
}

case "$cmd" in
  run)
    WORKTREE="${1:-/host/havel-3}"
    [ -d "$WORKTREE" ] || { echo "no such worktree: $WORKTREE" >&2; exit 1; }
    exec docker run -it --rm "${run_args[@]}" \
      $(mount_worktree "$WORKTREE") \
      -w "$WORKTREE" "$IMAGE" /bin/bash -l
    ;;

  exec)
    WORKTREE="${1:-/host/havel-3}"
    [ $# -ge 2 ] || { echo "exec needs a worktree and a command" >&2; exit 2; }
    shift
    [ -d "$WORKTREE" ] || { echo "no such worktree: $WORKTREE" >&2; exit 1; }
    exec docker run -i --rm "${run_args[@]}" \
      $(mount_worktree "$WORKTREE") \
      -w "$WORKTREE" "$IMAGE" "$@"
    ;;

  shell|sh)
    WORKTREE="${1:-/host/havel-3}"
    [ -d "$WORKTREE" ] || { echo "no such worktree: $WORKTREE" >&2; exit 1; }
    exec docker run -i --rm "${run_args[@]}" \
      $(mount_worktree "$WORKTREE") \
      -w "$WORKTREE" "$IMAGE" /bin/sh
    ;;

  probe)
    # Print the containment facts. Used to verify the sandbox still holds.
    # A probe is only meaningful if it reports FAILURES loudly, so every check
    # prints ok or LEAK and the script exits non-zero on any LEAK.
    PROBE_WORKTREE="${1:-/host/havel-3}"
    [ -d "$PROBE_WORKTREE" ] || { echo "no such worktree: $PROBE_WORKTREE" >&2; exit 1; }
    exec docker run -i --rm "${run_args[@]}" \
      $(mount_worktree "$PROBE_WORKTREE") \
      -w "$PROBE_WORKTREE" "$IMAGE" /bin/sh -c '
        leaks=0
        note() { printf "%-28s %s\n" "$1" "$2"; }
        note "identity" "uid=$(id -u) gid=$(id -g) home=$HOME"

        probe="$PWD/.sandbox_probe"
        if touch "$probe" 2>/dev/null; then
          note "$PWD" "WRITABLE (selected worktree)"
          rm -f "$probe"
        else
          note "$PWD" "NOT writable - LEAK (selected)"; leaks=$((leaks+1))
        fi

        # The whole point: sibling worktrees belong to other sessions.
        for sib in /host/*; do
          [ -d "$sib" ] || continue
          [ "$sib" = "$PWD" ] && continue
          p="$sib/.sandbox_probe"
          if touch "$p" 2>/dev/null; then
            rm -f "$p"; note "$sib" "WRITABLE - LEAK"; leaks=$((leaks+1))
          else
            note "$sib" "read-only ok"
          fi
        done

        for p in /usr /etc /opt /var /bin /sbin; do
          if [ -w "$p" ]; then note "$p" "WRITABLE - LEAK"; leaks=$((leaks+1))
          else note "$p" "read-only ok"; fi
        done
        for t in "$HOME/.cache" /tmp; do
          note "$t" "$(stat -f -c %T "$t" 2>/dev/null || echo nottmpfs)"
        done
        # gitw must still be armed, or destructive git is unguarded.
        st=$(/usr/bin/git stat 2>&1 | head -1)
        case "$st" in
          *PROTECTED*) note "gitw" "$st" ;;
          *) note "gitw" "$st - LEAK"; leaks=$((leaks+1)) ;;
        esac

        echo
        [ "$leaks" -eq 0 ] && echo "SANDBOX OK: no leaks" \
          || echo "SANDBOX LEAKS: $leaks"
        exit "$leaks"
      '
    ;;

  *) echo "usage: $(basename "$0") run [worktree] | exec <worktree> <cmd...> | sh [worktree] | probe [worktree]" >&2; exit 2 ;;
esac