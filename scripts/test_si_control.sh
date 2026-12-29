#!/bin/sh
# Host tests of the smartphone_integrator adapter that need no stock binary: the request
# ledger and policy (si_controller.c), and what a child of SI is started with (si_adapter.c).
set -eu
cd "$(dirname "$0")/../wireless/si"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
FLAGS="-std=gnu99 -g -O1 -Wall -Wextra -Werror -Wno-unused-result -D_GNU_SOURCE -fsanitize=address,undefined -I."

cc $FLAGS si_wire.c si_policy.c si_controller.c si_envv.c test_si_controller.c -lpthread -o "$OUT/controller"
"$OUT/controller"
# The rest of the adapter calls into the running stock process: leave it out of the link.
cc $FLAGS -DSI_STAGE2 -ffunction-sections -fdata-sections -Wl,--gc-sections \
    test_si_spawn_gal.c si_envv.c -ldl -lpthread -o "$OUT/spawn_gal"
"$OUT/spawn_gal"
