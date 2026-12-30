# server_end PID [SECONDS]: a server that is to end, by itself or after a signal, is waited for so long (20 s) and no longer.
# Then it is named, with its command line, and killed. Returns its exit status, and 124 if it had to be killed.
# (On 27 Dec 2026 a test failed before it had ordered the kill that ends its server, and `wait` stood behind a healthy server for
# 6.5 hours. Nothing here says that a server will end, so no shell file of the gate waits for one in another way.)
server_end(){
  local pid=$1 limit=${2:-20}
  local ended=(timeout --kill-after=1 "$limit" tail --sleep-interval=.1 --pid="$pid" -f /dev/null)
  [ "$pid" -gt 0 ] || return 127  # none was started; to tail 0 is no process, and to kill it is this shell's own group
  if ! "${ended[@]}"; then
    printf 'FAIL: server %s still runs after %s s, and is killed: %s\n' "$pid" "$limit" \
        "$(tr '\0' ' ' 2>/dev/null < "/proc/$pid/cmdline")" >&2
    kill -KILL "$pid" 2>/dev/null
    # One that is stuck in the kernel does not even end now: then nobody waits for it.
    if "${ended[@]}"; then wait "$pid" 2>/dev/null || :; fi
    return 124
  fi
  wait "$pid" 2>/dev/null
}
