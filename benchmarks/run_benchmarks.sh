#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BIN="${NOTEPADX_BENCH_BIN:-${ROOT_DIR}/build/notepadx}"
RESULTS_FILE="${NOTEPADX_BENCH_RESULTS:-${SCRIPT_DIR}/RESULTS.md}"
RAW_FILE="${RESULTS_FILE%.md}.raw.tsv"
RUNS="${NOTEPADX_BENCH_RUNS:-5}"
PROFILE="${NOTEPADX_BENCH_PROFILE:-empty}"
SHAPE="${NOTEPADX_BENCH_SHAPE:-ascii-lines}"
WRAP="${NOTEPADX_BENCH_WRAP:-false}"

die() { printf '%s\n' "$*" >&2; exit 1; }
[[ -x "$BIN" ]] || die "Build NotepadX first or set NOTEPADX_BENCH_BIN."
[[ "$RUNS" =~ ^[1-9][0-9]*$ ]] && (( RUNS >= 3 )) || die "Use at least three samples."
[[ "$PROFILE" == empty || "$PROFILE" == populated ]] || die "Use profile empty or populated."
[[ "$SHAPE" == ascii-lines || "$SHAPE" == single-line || "$SHAPE" == unicode-lines ]] || die "Unknown fixture shape."
[[ "$WRAP" == true || "$WRAP" == false ]] || die "Set NOTEPADX_BENCH_WRAP to true or false."

TMP_DIR="$(mktemp -d /tmp/notepadx-benchmark.XXXXXX)"
memory_pid=''
cleanup() {
    if [[ -n "$memory_pid" ]]; then
        kill "$memory_pid" 2>/dev/null || true
        wait "$memory_pid" 2>/dev/null || true
    fi
    rm -rf -- "$TMP_DIR"
}
trap cleanup EXIT

isolated_env() {
    local profile
    profile="$(mktemp -d "${TMP_DIR}/profile.XXXXXX")"
    mkdir -m 700 "$profile/config" "$profile/data" "$profile/cache" "$profile/runtime"
    # Retain the display connection when the compositor path is relative to XDG_RUNTIME_DIR.
    local display_env=()
    if [[ -n "${WAYLAND_DISPLAY:-}" && "${WAYLAND_DISPLAY}" != /* ]]; then
        display_env+=("WAYLAND_DISPLAY=${XDG_RUNTIME_DIR:?A Wayland session requires XDG_RUNTIME_DIR}/${WAYLAND_DISPLAY}")
    fi
    if [[ "$PROFILE" == populated ]]; then
        mkdir -p "$profile/data/NotepadX/documents"
        printf '%s' 'restored benchmark text' >"$profile/data/NotepadX/documents/bench-restored"
        printf '%s\n' '{"version":1,"activeTabIndex":0,"tabs":[{"id":"bench-restored","title":"Restored fixture","filePath":""}]}' \
            >"$profile/data/NotepadX/session.json"
        # Seed an archive alongside the session to exercise a populated profile.
        printf '%s\n' '[{"id":"a","content":"Archived text A"},{"id":"b","content":"Archived text B"},{"id":"c","content":"Archived text C"}]' \
            >"$profile/data/NotepadX/trash.json"
    fi
    if [[ "$PROFILE" == populated || "$WRAP" == true ]]; then
        mkdir -p "$profile/config/NotepadX"
        printf '{"fontName":"Monospace","wordWrap":%s}\n' "$WRAP" >"$profile/config/NotepadX/settings.json"
    fi
    PROFILE_ENV=("${display_env[@]}" "XDG_CONFIG_HOME=$profile/config" "XDG_DATA_HOME=$profile/data"
                 "XDG_CACHE_HOME=$profile/cache" "XDG_RUNTIME_DIR=$profile/runtime")
}

field() {
    local name=$1
    awk -v key="$name" '{for (i=2; i<=NF; ++i) if (index($i, key "=")==1) {print substr($i, length(key)+2); exit}}'
}

verify_result() {
    local line=$1 expected_tabs=$2 expected_bytes=$3
    local tabs bytes
    tabs="$(field tabs <<< "$line")"
    bytes="$(field bytes <<< "$line")"
    [[ "$tabs" == "$expected_tabs" && "$bytes" == "$expected_bytes" ]] ||
        die "Expected ${expected_tabs} tabs and ${expected_bytes} bytes. Got: $line"
}

restored_bytes=0
[[ "$PROFILE" != populated ]] || restored_bytes=23
raw="$TMP_DIR/raw.tsv"
printf 'workload\titeration\tinitial_frame_ms\tinitialized_ms\topen_ms\topen_to_frame_ms\tfinal_frame_ms\trestored_tabs\trestored_bytes\ttabs\tbytes\tbackend\tpeak_rss_kib\trestored_ms\tpath_ms\tread_ms\tdecode_ms\tinstall_ms\teditor_insert_ms\teditor_other_ms\n' > "$raw"

run_sample() {
    local workload=$1 iteration=$2 expected_tabs=$3 expected_bytes=$4
    shift 4
    isolated_env
    local output line peak
    output="$(timeout 45s env "${PROFILE_ENV[@]}" "$BIN" "$@")" || die "Failed workload: $workload"
    line="$(awk '/^BENCHMARK_RESULT / {print; exit}' <<< "$output")"
    verify_result "$line" "$expected_tabs" "$expected_bytes"
    [[ "$(field restored_tabs <<< "$line")" == 1 && "$(field restored_bytes <<< "$line")" == "$restored_bytes" ]] ||
        die "Unexpected initial tab state: $line"
    peak="$(field peak_rss_kib <<< "$line")"
    [[ "$peak" =~ ^[0-9]+$ || "$peak" == NA ]] || die "Invalid peak RSS: $line"
    printf '%s\t%s' "$workload" "$iteration" >> "$raw"
    local metric value
    for metric in initial_frame_ms initialized_ms open_ms open_to_frame_ms final_frame_ms restored_tabs restored_bytes tabs bytes backend; do
        value="$(field "$metric" <<< "$line")"
        [[ -n "$value" ]] || die "Missing ${metric}: $line"
        printf '\t%s' "$value" >> "$raw"
    done
    printf '\t%s' "$peak" >> "$raw"
    for metric in restored_ms path_ms read_ms decode_ms install_ms editor_insert_ms editor_other_ms; do
        value="$(field "$metric" <<< "$line")"
        [[ -n "$value" ]] || die "Missing ${metric}: $line"
        printf '\t%s' "$value" >> "$raw"
    done
    printf '\n' >> "$raw"
}

sizes=(1 10 50)
for size in "${sizes[@]}"; do
    # Generate exact byte counts without cutting a multibyte character at the end.
    awk -v remaining="$((size * 1024 * 1024))" -v shape="$SHAPE" 'BEGIN {
        line="The quick brown fox jumps over the lazy dog 1234567890.\n"
        if (shape == "single-line") line="abcdefghijklmnopqrstuvwxyz0123456789"
        if (shape == "unicode-lines") line="éλ中🚀éλ中🚀éλ中🚀éλ中🚀\n"
        while (remaining >= length(line)) { printf "%s", line; remaining -= length(line) }
        for (i=0; i<remaining; ++i) printf "x"
    }' >"$TMP_DIR/${size}mib.txt"
done

for ((run=1; run<=RUNS; ++run)); do
    run_sample startup "$run" 1 "$restored_bytes" --bench-startup
    for i in "${!sizes[@]}"; do
        size="${sizes[$(((i + run - 1) % ${#sizes[@]}))]}"
        tabs=1
        [[ "$PROFILE" != populated ]] || tabs=2
        bytes=$((size * 1024 * 1024 + restored_bytes))
        run_sample "open-${size}mib" "$run" "$tabs" "$bytes" --bench-open "$TMP_DIR/${size}mib.txt"
        run_sample "launch-${size}mib" "$run" "$tabs" "$bytes" --bench-startup "$TMP_DIR/${size}mib.txt"
    done
done

memory="$TMP_DIR/memory.tsv"
printf 'workload\ttabs\tbytes\trss_kib\tpss_kib\n' > "$memory"
measure_memory() {
    local workload=$1 expected_tabs=$2 expected_bytes=$3
    shift 3
    isolated_env
    local output="$TMP_DIR/ready.out" line='' rss pss
    env "${PROFILE_ENV[@]}" "$BIN" --bench-ready "$@" >"$output" &
    memory_pid=$!
    for ((attempt=0; attempt<450; ++attempt)); do
        line="$(awk '/^BENCHMARK_RESULT / {print; exit}' "$output")"
        [[ -z "$line" ]] || break
        kill -0 "$memory_pid" 2>/dev/null || die "Memory workload exited before its ready signal."
        sleep 0.1
    done
    verify_result "$line" "$expected_tabs" "$expected_bytes"
    rss="$(awk '/^VmRSS:/ {print $2; exit}' "/proc/$memory_pid/status")"
    pss="$(awk '/^Pss:/ {print $2; exit}' "/proc/$memory_pid/smaps_rollup" 2>/dev/null || true)"
    [[ -n "$rss" ]] || die "Could not sample RSS for $workload."
    printf '%s\t%s\t%s\t%s\t%s\n' "$workload" "$expected_tabs" "$expected_bytes" "$rss" "${pss:-NA}" >> "$memory"
    kill "$memory_pid"
    wait "$memory_pid" 2>/dev/null || true
    memory_pid=''
}

measure_memory idle 1 "$restored_bytes"
files=()
initial_tabs=0
[[ "$PROFILE" != populated ]] || initial_tabs=1
for i in {1..50}; do
    fixture="$TMP_DIR/tab_${i}.txt"
    printf 'tab content\n' > "$fixture"
    files+=("$fixture")
    if (( i == 10 || i == 50 )); then
        measure_memory "${i}-files" "$((i + initial_tabs))" "$((i * 12 + restored_bytes))" "${files[@]}"
    fi
done

median() {
    awk -F '\t' -v name="$1" -v col="$2" '$1==name {print $col}' "$raw" | sort -n |
        awk '{sample[NR]=$1} END {if (NR % 2) print sample[(NR+1)/2]; else print (sample[NR/2]+sample[NR/2+1])/2}'
}
threshold() { awk -v v="$1" -v target="$2" 'BEGIN {print v < target ? "PASS" : "FAIL"}'; }
mib() { awk -v kib="$1" 'BEGIN {if (kib=="NA") print "NA"; else printf "%.2f", kib / 1024}'; }

mkdir -p "$(dirname "$RESULTS_FILE")"
cp "$raw" "$RAW_FILE"
cp "$memory" "${RESULTS_FILE%.md}.memory.tsv"
{
    printf '# NotepadX Performance Benchmark Results\n\n'
    printf 'Generated %s UTC\n\n' "$(date -u +'%Y-%m-%d %H:%M:%S')"
    printf 'Platform `%s`\n\n' "$(uname -srm)"
    printf 'Source revision `%s` (worktree at run time), binary SHA-256 `%s`\n\n' \
        "$(git -C "$ROOT_DIR" rev-parse HEAD)" "$(sha256sum "$BIN" | awk '{print $1}')"
    if [[ -n "$(git -C "$ROOT_DIR" status --porcelain -- src CMakeLists.txt benchmarks/run_benchmarks.sh)" ]]; then
        printf 'Application or benchmark changes were present in the worktree.\n\n'
    fi
    cache="$(dirname "$BIN")/CMakeCache.txt"
    if [[ -f "$cache" ]]; then
        printf 'Adjacent CMake cache (build provenance is unverified)\n\n'
        printf '\x60\x60\x60text\n'
        awk '/^CMAKE_(BUILD_TYPE|CXX_COMPILER|CXX_FLAGS[A-Z_]*):/ {print}' "$cache"
        printf '\x60\x60\x60\n\n'
    fi
    printf 'Profile `%s`, fixture shape `%s`, wrapping `%s`. Fresh profile per sample. File cache warm/uncontrolled. %s timing samples per workload.\n\n' \
        "$PROFILE" "$SHAPE" "$WRAP" "$RUNS"
    printf 'Timing starts at entry to main. The first-frame endpoint is GTK after-paint. Pre-main startup is outside this interval.\n\n'
    startup="$(median startup 3)"
    printf 'Median startup **%s ms** (target < 200 ms, **%s**).\n\n' "$startup" "$(threshold "$startup" 200)"
    printf '| File size | Launch with file to frame | Open request to completion | Open to content frame | Open-to-frame target | Status |\n'
    printf '|---|---:|---:|---:|---:|---|\n'
    targets=(100 300 1000)
    for i in "${!sizes[@]}"; do
        size="${sizes[$i]}"
        latency="$(median "open-${size}mib" 6)"
        printf '| %s MiB | %s ms | %s ms | %s ms | < %s ms | %s |\n' "$size" \
            "$(median "launch-${size}mib" 7)" "$(median "open-${size}mib" 5)" "$latency" "${targets[$i]}" "$(threshold "$latency" "${targets[$i]}")"
    done
    printf '\n| Memory workload | Verified tabs | Verified document bytes | RSS (MiB) | PSS (MiB) | RSS target | Status |\n'
    printf '|---|---:|---:|---:|---:|---:|---|\n'
    while IFS=$'\t' read -r workload tabs bytes rss pss; do
        [[ "$workload" != workload ]] || continue
        case "$tabs" in
            1) target=25 ;;
            10) target=35 ;;
            50) target=80 ;;
            *) target='' ;;
        esac
        target_label='N/A'
        status='N/A'
        if [[ -n "$target" ]]; then
            target_label="< $target MiB"
            status="$(threshold "$rss" "$((target * 1024))")"
        fi
        printf '| %s | %s | %s | %s | %s | %s | %s |\n' \
            "$workload" "$tabs" "$bytes" "$(mib "$rss")" "$(mib "$pss")" "$target_label" "$status"
    done < "$memory"
    printf '\nThe raw timing samples include path resolution, read, decode, GTK installation, the editor insertion call, other set-text messages, process peak RSS through the measured frame, and display backend. Insertion and other set-text timings are within GTK installation. Memory readings were taken after the ready frame.\n'
} > "$RESULTS_FILE"

printf 'Results written to %s and %s\n' "$RESULTS_FILE" "$RAW_FILE"
