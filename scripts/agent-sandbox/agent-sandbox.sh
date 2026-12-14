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
  -v /host:/host:rw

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

case "$cmd" in
  run)
    WORKTREE="${1:-/host/havel-3}"
    [ -d "$WORKTREE" ] || { echo "no such worktree: $WORKTREE" >&2; exit 1; }
    exec docker run -it --rm "${run_args[@]}" \
      -w "$WORKTREE" "$IMAGE" /bin/bash -l
    ;;

  exec)
    WORKTREE="${1:-/host/havel-3}"
    [ $# -ge 2 ] || { echo "exec needs a worktree and a command" >&2; exit 2; }
    shift
    [ -d "$WORKTREE" ] || { echo "no such worktree: $WORKTREE" >&2; exit 1; }
    exec docker run -i --rm "${run_args[@]}" \
      -w "$WORKTREE" "$IMAGE" "$@"
    ;;

  shell|sh)
    WORKTREE="${1:-/host/havel-3}"
    exec docker run -i --rm "${run_args[@]}" \
      -w "$WORKTREE" "$IMAGE" /bin/sh
    ;;

  probe)
    # Print the containment facts. Used to verify the sandbox still holds.
    exec docker run -i --rm "${run_args[@]}" -w /host \
      "$IMAGE" /bin/sh -c '
        printf "uid=%s gid=%s home=%s\n" "$(id -u)" "$(id -g)" "$HOME"
        probe=/host/havel-3/.sandbox_probe
        if touch "$probe" 2>/dev/null; then
          echo "worktree: WRITABLE (only writable host path)"
          rm -f "$probe"
        else
          echo "worktree: NOT writable"
        fi
        for p in /usr /etc /opt /var /bin /sbin; do
          printf "%-5s " "$p"
          [ -w "$p" ] && echo "WRITABLE - sandbox LEAK" || echo "read-only ok"
        done
        printf "%-22s " "~/.cache"
        stat -f -c %T "$HOME/.cache" 2>/dev/null || echo nottmpfs
        printf "%-22s " "/tmp"
        stat -f -c %T /tmp 2>/dev/null || echo nottmpfs
      '
    ;;

  *) echo "usage: $(basename "$0") run [worktree] | exec <worktree> <cmd...> | sh [worktree] | probe" >&2; exit 2 ;;
esac