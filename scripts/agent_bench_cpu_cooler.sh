#!/usr/bin/env bash
# Runs the CPU-cooler design-agent benchmark under a hard wall cap and profiles the result.
#
# The prompt is deliberately too large for a local model to finish inside the cap: the point is the
# profile, not the verdict. The run reproduces the product (UI) configuration: single topology, full
# tool surface, no automatic design-graph finishing and unlimited viewport reviews.
#
# Usage: scripts/agent_bench_cpu_cooler.sh [WALL_MINUTES]   (default 15)
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUTPUT_DIR="$(realpath -m "${GLADIUS_AGENT_BENCH_OUTPUT:-$REPO_ROOT/out/agent_bench_cpu_cooler}")"
CONFIGURE_PRESET="${GLADIUS_CMAKE_CONFIGURE_PRESET:-linux-releaseWithDebug}"
BUILD_PRESET="${GLADIUS_CMAKE_BUILD_PRESET:-$CONFIGURE_PRESET}"
TEST_PRESET="${GLADIUS_CTEST_PRESET:-ReleaseWithDebug}"

export GLADIUS_RUN_AGENT_BENCH=1
export GLADIUS_AGENT_BENCH_TASKS="cpu_cooler"
export GLADIUS_AGENT_BENCH_OUTPUT="$OUTPUT_DIR"
# UI-equivalent agent configuration.
export GLADIUS_AGENT_BENCH_TOOL_SURFACE="${GLADIUS_AGENT_BENCH_TOOL_SURFACE:-full}"
export GLADIUS_AGENT_BENCH_AUTO_FINISH_GRAPH=0
export GLADIUS_AGENT_BENCH_MAX_VIEWPORT_REVIEWS="${GLADIUS_AGENT_BENCH_MAX_VIEWPORT_REVIEWS:-0}"
# Wall cap: AgentLoop checks it between turns, so the run ends at cap + one in-flight turn. Keep the
# per-turn HTTP timeout well below the cap, otherwise a single slow local turn eats all of it.
export GLADIUS_AGENT_BENCH_WALL_MINUTES="${1:-${GLADIUS_AGENT_BENCH_WALL_MINUTES:-15}}"
export GLADIUS_AGENT_BENCH_TIMEOUT_SECONDS="${GLADIUS_AGENT_BENCH_TIMEOUT_SECONDS:-240}"

echo "[cpu-cooler-bench] cap=${GLADIUS_AGENT_BENCH_WALL_MINUTES}min surface=${GLADIUS_AGENT_BENCH_TOOL_SURFACE} output=${OUTPUT_DIR}"

cd "$REPO_ROOT/gladius"
cmake --preset "$CONFIGURE_PRESET" >/dev/null
cmake --build --preset "$BUILD_PRESET"
# The wall cap is agtest's own; give ctest slack for the cap plus the judge/geometry phases.
ctest --preset "$TEST_PRESET" -R "DesignAgentBench\.(CpuCooler|Report)" \
    --timeout $(( (GLADIUS_AGENT_BENCH_WALL_MINUTES + 10) * 60 )) --output-on-failure

TRACE="$OUTPUT_DIR/cpu_cooler/trace.jsonl"
if [[ -f "$TRACE" ]]; then
    python3 "$REPO_ROOT/scripts/agent_bench_profile.py" "$TRACE" | tee "$OUTPUT_DIR/cpu_cooler/profile.txt"
else
    echo "[cpu-cooler-bench] no trace at $TRACE (run did not execute)" >&2
fi
echo "[cpu-cooler-bench] results=$OUTPUT_DIR/results.json"
