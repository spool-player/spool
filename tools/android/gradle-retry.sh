#!/usr/bin/env bash

# Run a Gradle-driven command, retrying only when it failed resolving
# dependencies over the network: Maven Central answers bursts from shared CI
# addresses with 429, and mirrors have 5xx moments. Anything else, a compile
# error included, fails at once.
#
#   gradle_retry COMMAND [ARG...]
#
# GRADLE_RETRY_DELAYS lists the seconds to wait before each retry (default
# "30 90 180", so four attempts); up to a third of each is added as jitter so
# parallel jobs that were throttled together do not return together.
# GRADLE_RETRY_STOP is a glob of gradlew scripts whose daemons are stopped
# before a retry.

GRADLE_NETWORK_FAILURE='Received status code (429|5[0-9]{2})|Too Many Requests|Server returned HTTP response code: (429|5[0-9]{2})|(Connect|Read) timed out|SocketTimeoutException|Connection reset|Connection refused|Remote host terminated the handshake|UnknownHostException|No route to host'

gradle_retry() {
  local delays log status attempt=1 delay
  read -r -a delays <<<"${GRADLE_RETRY_DELAYS:-30 90 180}"
  log="$(mktemp)"
  while :; do
    status=0
    "$@" 2>&1 | tee "$log" || status=${PIPESTATUS[0]}
    if [[ $status -eq 0 ]]; then
      rm -f "$log"
      return 0
    fi
    if ! grep -Eq "$GRADLE_NETWORK_FAILURE" "$log"; then
      rm -f "$log"
      echo "error: $1 failed (exit $status) without a network resolution error; not retrying" >&2
      return "$status"
    fi
    if [[ $attempt -gt ${#delays[@]} ]]; then
      rm -f "$log"
      echo "error: $1 still failed resolving dependencies after $attempt attempts" >&2
      return "$status"
    fi
    delay=${delays[attempt - 1]}
    delay=$((delay + RANDOM % (delay / 3 + 1)))
    echo "Gradle dependency resolution failed on the network (attempt $attempt):" >&2
    grep -Eo "$GRADLE_NETWORK_FAILURE" "$log" | sort | uniq -c >&2
    echo "Retrying in ${delay}s..." >&2
    # A daemon left over from the failed attempt would hold its state; the
    # dependency cache stays, since Gradle never caches a 429 or 5xx.
    local gradlew
    for gradlew in ${GRADLE_RETRY_STOP:-}; do
      if [[ -x "$gradlew" ]]; then
        "$gradlew" --stop >/dev/null 2>&1 || true
      fi
    done
    sleep "$delay"
    attempt=$((attempt + 1))
  done
}
