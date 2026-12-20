#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '/^static volatile unsigned poll_expected_ms=/,/^typedef struct .*live_item_t;$/p' main/main.c > "$tmp/live_generated.h"
sed '/^static bool save_event_usb/,$d' main/recorder.inc > "$tmp/record_generated.h"
gcc -std=gnu17 -Wall -Wextra -Werror -Imain -I"$tmp" main/modbus_codec.c tests/host.c -l:libcjson.so.1 -lm -o "$tmp/check"
"$tmp/check"
cmp main/index.html web/index.html
sed -n '/^<script>/,/^<\/script>/p' web/index.html |sed '1d;$d'|node --check
node tests/ui.cjs
sed -n '/^#define INTERNAL_ARCHIVE_MAX_BYTES/p;/^static void storage_selected(/,/^}/p;/^static bool valid_archive_filename(/,/^}/p;/^static unsigned internal_archive_size(/,/^}/p;/^static bool prune_internal_archive(/,/^}/p;/^static unsigned archive_setting_uint(/,/^}/p;/^static unsigned archive_file_max_bytes(/,/^}/p' main/main.c > "$tmp/archive_generated.h"
gcc -std=gnu17 -Wall -Wextra -Werror -I"$tmp" tests/archive.c -o "$tmp/archive"
(cd "$tmp" && ./archive)
python3 -B tests/rtu.py
gcc -std=gnu17 -Wall -Wextra -Werror -Imain -I"$tmp" tests/record_io.c -o "$tmp/record"
(cd "$tmp" && ./record)
sed -n '/^typedef struct {/,/^static network_settings_t net=/p;/^static bool network_valid(/,/^}/p' main/network.inc > "$tmp/network_generated.h"
gcc -std=gnu17 -Wall -Wextra -Werror -I"$tmp" tests/network.c -o "$tmp/net"
"$tmp/net"
python3 tests/profile.py
