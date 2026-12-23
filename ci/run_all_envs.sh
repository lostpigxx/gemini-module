#!/usr/bin/env bash
set -uo pipefail

green()  { printf '\033[32m%s\033[0m\n' "$*"; }
red()    { printf '\033[31m%s\033[0m\n' "$*"; }
header() { printf '\n\033[1;36m========== %s ==========\033[0m\n' "$*"; }

FAIL=0

for env in ${ENVS:-valkey9}; do
  header "Building $env"
  set --
  if [ "$env" = valkey9 ]; then
    deps_image="${VALKEY9_DEPS_IMAGE:-gemini-module:valkey9-deps-v1}"
    if ! docker image inspect "$deps_image" >/dev/null 2>&1; then
      if [ -n "${VALKEY9_DEPS_IMAGE:-}" ] || [ "${OFFLINE:-0}" = 1 ]; then
        red "Missing Valkey 9 dependency image $deps_image (see ci/README.md)"
        FAIL=1
        continue
      fi
      base_args=()
      if [ -n "${VALKEY9_BASE_IMAGE:-}" ]; then
        base_args=(--build-arg "BASE_IMAGE=$VALKEY9_BASE_IMAGE")
      elif ! docker image inspect valkey/valkey:9.1.1 >/dev/null 2>&1 && docker image inspect valkey/valkey:9.1 >/dev/null 2>&1; then
        base_args=(--build-arg "BASE_IMAGE=valkey/valkey:9.1")
      fi
      if ! docker build "${base_args[@]}" -f ci/Dockerfile.valkey9-deps -t "$deps_image" .; then
        red "Failed to build Valkey 9 dependency image $deps_image (ci/Dockerfile.valkey9-deps)"
        FAIL=1
        continue
      fi
    fi
    set -- --network=none --pull=false --build-arg "VALKEY9_DEPS_IMAGE=$deps_image"
  fi
  if ! docker build "$@" -f "Dockerfile.$env" -t "gemini-module:$env" .; then
    red "FAIL: docker build $env"
    FAIL=1
    continue
  fi

  header "Testing $env"
  if ! docker run --rm ${SOAK_DURATION_SEC:+-e SOAK_DURATION_SEC="$SOAK_DURATION_SEC"} "gemini-module:$env"; then
    red "FAIL: tests $env"
    FAIL=1
  else
    green "PASS: $env"
  fi
done

echo
if [ "$FAIL" -ne 0 ]; then
  red "Some environments FAILED"
  exit 1
else
  green "All environments PASSED"
fi
