#!/bin/bash
set -euo pipefail

# ==============================================================
#  Cortrix Container Entrypoint
#  env setup → pre-flight checks → data dir init → supervisord
# ==============================================================

echo "============================================"
echo "  Cortrix v1.0.0-rc.2"
echo "  Semantic Storage for the Agentic Era"
echo "============================================"

# ---------- 1. Environment defaults ----------
export CORTRIX_DATA_DIR="${CORTRIX_DATA_DIR:-/data}"
export CORTRIX_HTTP_PORT="${CORTRIX_HTTP_PORT:-8420}"
export CORTRIX_SERVER_PORT="${CORTRIX_SERVER_PORT:-$CORTRIX_HTTP_PORT}"
export CORTRIX_LOG_LEVEL="${CORTRIX_LOG_LEVEL:-info}"
export CORTRIX_ENABLE_MEMORY="${CORTRIX_ENABLE_MEMORY:-true}"

export CORTRIX_LLM_ENABLED="${CORTRIX_LLM_ENABLED:-false}"
case "$CORTRIX_LLM_ENABLED" in
    true)
        export CORTRIX_LLM_PROVIDER="${CORTRIX_LLM_PROVIDER:-openai}"
        export CORTRIX_LLM_MODEL="${CORTRIX_LLM_MODEL:-gpt-4o-mini}"
        export CORTRIX_LLM_BASE_URL="${CORTRIX_LLM_BASE_URL:-https://api.openai.com/v1}"
        export CORTRIX_LLM_API_KEY="${CORTRIX_LLM_API_KEY:-}"
        ;;
    false)
        export CORTRIX_LLM_PROVIDER="disabled"
        export CORTRIX_LLM_MODEL="disabled"
        export CORTRIX_LLM_BASE_URL=""
        export CORTRIX_LLM_API_KEY=""
        ;;
    *)
        echo "ERROR: CORTRIX_LLM_ENABLED must be true or false"
        exit 1
        ;;
esac

export CORTRIX_EMBEDDING_MODEL="${CORTRIX_EMBEDDING_MODEL:-bge-m3-onnx}"
export CORTRIX_SPC_WORKERS="${CORTRIX_SPC_WORKERS:-2}"
export CORTRIX_SPC_QUEUE_SIZE="${CORTRIX_SPC_QUEUE_SIZE:-100}"

export CORTRIX_WEB_UI_ENABLED="${CORTRIX_WEB_UI_ENABLED:-true}"
export CORTRIX_WEB_UI_PATH="${CORTRIX_WEB_UI_PATH:-/ui}"
# The C++ server mounts the SPA at "/" when this dir is set (bootstrap.cpp).
if [ "$CORTRIX_WEB_UI_ENABLED" = "true" ]; then
    export CORTRIX_WEB_UI_DIR="${CORTRIX_WEB_UI_DIR:-/app/web-ui}"
fi
# ---------- 1b. First-run provisioning (PROFILE != lite) ----------
# Models and the docling/paddleocr parser stack are NOT baked into the image;
# quickstart (the default) and full provision models into the /data volume on
# first run so they persist across restarts. Only full provisions the parser
# stack; quickstart and lite keep the plain-text (txt/md) parser path.
# PROFILE=lite skips provisioning: txt/md ingestion + BM25 still work, embedding
# runs in stub mode, and PDF/Office/HTML/image parsing is unavailable.
export CORTRIX_PROFILE="${CORTRIX_PROFILE:-quickstart}"
case "$CORTRIX_PROFILE" in
    quickstart|full|lite) ;;
    *)
        echo "ERROR: CORTRIX_PROFILE must be quickstart, full, or lite"
        exit 1
        ;;
esac
CORTRIX_MODELS_DIR="$CORTRIX_DATA_DIR/models"
CORTRIX_OCR_VENV="$CORTRIX_DATA_DIR/ocr_venv"
# Keep parser model caches on the volume so they persist across restarts.
# DEFECT#7 root cause: docling's layout/TableFormer models load via huggingface_hub
# into HF_HOME. On a fresh volume HF_HOME is empty, so the FIRST PDF parse downloads
# ~0.5GB from the HF Hub on the hot path; unauthenticated (no HF_TOKEN) that is
# rate-limited to ~100-150s, which blows the 60s parser subprocess timeout → the
# document errors as "All parsers failed". HF_HOME is already on the volume, but an
# empty cache still pays the download on first use — so (2b) below pre-warms it
# during provisioning, and after provisioning we flip the runtime to offline so a
# warm cache never pays online revalidation latency. The server exports these before
# launch and posix_spawn passes environ through, so the docling_bridge subprocess
# inherits them. DOCLING_CACHE_DIR pins docling's own scratch dir (sentinel lives
# there); the actual models cache under HF_HOME.
export HF_HOME="${HF_HOME:-$CORTRIX_DATA_DIR/cache/huggingface}"
export PADDLE_PDX_CACHE_HOME="${PADDLE_PDX_CACHE_HOME:-$CORTRIX_DATA_DIR/cache/paddlex}"
export DOCLING_CACHE_DIR="${DOCLING_CACHE_DIR:-$CORTRIX_DATA_DIR/cache/docling}"
mkdir -p "$CORTRIX_MODELS_DIR" "$HF_HOME" "$PADDLE_PDX_CACHE_HOME" "$DOCLING_CACHE_DIR" 2>/dev/null || true

PROFILE_CONFIG=/app/config/cortrix.yaml
PROFILE_CONFIG_BACKUP=/app/config/cortrix.yaml.pre-lite

# CUDA images carry this marker. The NVIDIA CUDA base image also carries a
# NVIDIA_REQUIRE_CUDA constraint, which the NVIDIA Container Toolkit evaluates
# against the host driver before this entrypoint runs.
if [ "${CORTRIX_ONNX_RUNTIME_FLAVOR:-cpu}" = "cuda" ]; then
    CUDA_PREFLIGHT_FAILED=0
    CUDA_EP_LIBRARY=/usr/local/lib/libonnxruntime_providers_cuda.so

    yaml_config_value() {
        python3 - "$PROFILE_CONFIG" "$1" "$2" <<'PY'
import sys
import yaml

path, section_name, key = sys.argv[1:]
with open(path, encoding="utf-8") as stream:
    document = yaml.safe_load(stream) or {}
section = document.get(section_name) or {}
value = section.get(key)
if isinstance(value, bool):
    print("true" if value else "false")
elif value is not None:
    print(value)
PY
    }

    EMBEDDING_EP="${CORTRIX_EMBEDDING_EXECUTION_PROVIDER:-}"
    if [ -z "$EMBEDDING_EP" ]; then
        EMBEDDING_EP="${CORTRIX_EMBEDDING_DEVICE:-}"
    fi
    if [ -z "$EMBEDDING_EP" ]; then
        EMBEDDING_EP="$(yaml_config_value embedding execution_provider)"
    fi
    if [ -z "$EMBEDDING_EP" ]; then
        EMBEDDING_EP="$(yaml_config_value embedding gpu_provider)"
    fi
    EMBEDDING_EP="${EMBEDDING_EP:-auto}"

    RERANKER_EP="${CORTRIX_RERANKER_EXECUTION_PROVIDER:-}"
    if [ -z "$RERANKER_EP" ]; then
        RERANKER_LEGACY="${CORTRIX_RERANKER_USE_COREML:-}"
        case "$(printf '%s' "$RERANKER_LEGACY" | tr '[:upper:]' '[:lower:]')" in
            1|true|yes|on) RERANKER_EP=coreml ;;
        esac
    fi
    if [ -z "$RERANKER_EP" ]; then
        RERANKER_EP="$(yaml_config_value reranker execution_provider)"
    fi
    if [ -z "$RERANKER_EP" ]; then
        RERANKER_LEGACY="$(yaml_config_value reranker use_coreml)"
        case "$(printf '%s' "$RERANKER_LEGACY" | tr '[:upper:]' '[:lower:]')" in
            1|true|yes|on) RERANKER_EP=coreml ;;
        esac
    fi
    RERANKER_EP="${RERANKER_EP:-auto}"
    EMBEDDING_EP="$(printf '%s' "$EMBEDDING_EP" | tr '[:upper:]' '[:lower:]')"
    RERANKER_EP="$(printf '%s' "$RERANKER_EP" | tr '[:upper:]' '[:lower:]')"

    CUDA_PREFLIGHT_REQUIRED=0
    case "$EMBEDDING_EP" in
        auto|cuda) CUDA_PREFLIGHT_REQUIRED=1 ;;
    esac
    case "$RERANKER_EP" in
        auto|cuda) CUDA_PREFLIGHT_REQUIRED=1 ;;
    esac

    if [ "$CUDA_PREFLIGHT_REQUIRED" -eq 0 ]; then
        echo "[cuda] GPU pre-flight skipped; no component requests auto or cuda"
    else

        cuda_preflight_error() {
            echo "ERROR: CUDA pre-flight: $1"
            CUDA_PREFLIGHT_FAILED=1
        }

        [ "$(uname -m)" = "x86_64" ] || \
            cuda_preflight_error "the CUDA image supports Linux x86_64 only"
        if ! command -v nvidia-smi >/dev/null 2>&1; then
            cuda_preflight_error "nvidia-smi is not visible; install and configure NVIDIA Container Toolkit"
        elif ! nvidia-smi -L >/dev/null 2>&1; then
            cuda_preflight_error "no NVIDIA GPU is visible inside the container (NVIDIA_VISIBLE_DEVICES=${NVIDIA_VISIBLE_DEVICES:-unset})"
        else
            echo "[cuda] visible devices:"
            nvidia-smi -L
            echo "[cuda] container CUDA ${CUDA_VERSION:-unknown}; host driver $(nvidia-smi --query-gpu=driver_version --format=csv,noheader | head -n 1)"
        fi

        if [ ! -r "$CUDA_EP_LIBRARY" ]; then
            cuda_preflight_error "$CUDA_EP_LIBRARY is missing from the image"
        else
            CUDA_LDD_OUTPUT="$(ldd "$CUDA_EP_LIBRARY" 2>&1)" || \
                cuda_preflight_error "cannot inspect CUDA provider dependencies"
            if printf '%s\n' "${CUDA_LDD_OUTPUT:-}" | grep -q 'not found'; then
                printf '%s\n' "$CUDA_LDD_OUTPUT"
                cuda_preflight_error "CUDA provider dependencies are unresolved; check driver injection and CUDA/cuDNN compatibility"
            fi
        fi

        if [ "$CUDA_PREFLIGHT_FAILED" -ne 0 ]; then
            if [ "$EMBEDDING_EP" = "cuda" ] || [ "$RERANKER_EP" = "cuda" ]; then
                echo "ERROR: explicit cuda execution_provider is fail-closed"
                exit 1
            fi
            echo "WARN: CUDA pre-flight failed; auto execution_provider will attempt a fresh CPU session"
        else
            echo "[cuda] device and runtime pre-flight passed"
        fi
    fi
fi

if [ "$CORTRIX_PROFILE" = "lite" ]; then
    # Non-empty model paths are fail-closed. Clear embedding and reranker paths
    # in the runtime copy so lite remains the only explicit stub profile.
    if [ ! -w "$PROFILE_CONFIG" ]; then
        echo "ERROR: PROFILE=lite must update $PROFILE_CONFIG, but it is not writable"
        exit 1
    fi
    if [ ! -f "$PROFILE_CONFIG_BACKUP" ]; then
        cp "$PROFILE_CONFIG" "$PROFILE_CONFIG_BACKUP"
    fi
    sed -i \
        -e 's|^  model_path:.*|  model_path: ""|' \
        -e 's|^  tokenizer_path:.*|  tokenizer_path: ""|' \
        -e 's|^  model_dir:.*|  model_dir: ""|' \
        "$PROFILE_CONFIG"
    if ! grep -q '^  model_path: ""$' "$PROFILE_CONFIG" || \
       ! grep -q '^  tokenizer_path: ""$' "$PROFILE_CONFIG" || \
       ! grep -q '^  model_dir: ""$' "$PROFILE_CONFIG"; then
        echo "ERROR: PROFILE=lite could not clear embedding and reranker model paths"
        exit 1
    fi
    echo "PROFILE=lite — embedding model paths cleared; skipping model/parser provisioning"
    echo "  (txt/md + BM25 available; embedding=explicit stub; PDF/image parsing off)"
else
    # A container restarted after lite mode retains its writable layer. Restore
    # the pre-lite config before enforcing the full-profile model contract.
    if [ -f "$PROFILE_CONFIG_BACKUP" ]; then
        cp "$PROFILE_CONFIG_BACKUP" "$PROFILE_CONFIG"
        rm -f "$PROFILE_CONFIG_BACKUP"
    fi
    # (1) Pinned, quantized ONNX embedding + reranker assets → data volume.
    # download-models.sh verifies exact sizes and SHA-256 values on every boot,
    # reuses valid cached files, and atomically replaces invalid partial files.
    echo "[provision] verifying pinned embedding and reranker assets"
    bash /app/scripts/download-models.sh "$CORTRIX_MODELS_DIR"
    for _asset in \
        "$CORTRIX_MODELS_DIR/bge-m3/model.onnx" \
        "$CORTRIX_MODELS_DIR/bge-m3/tokenizer.json" \
        "$CORTRIX_MODELS_DIR/bge-reranker-v2-m3/model.onnx" \
        "$CORTRIX_MODELS_DIR/bge-reranker-v2-m3/tokenizer.json"; do
        if [ ! -s "$_asset" ] || [ -L "$_asset" ]; then
            echo "ERROR: real embedding/reranker asset is missing or unsafe: $_asset"
            exit 1
        fi
    done

    # QuickStart intentionally keeps only the stdlib text parser path. The full
    # profile retains the optional docling/paddleocr provisioning below.
    if [ "$CORTRIX_PROFILE" = "full" ]; then
    # (2) docling/paddleocr parser stack → venv on the data volume.
    # Self-healing gate: re-provision whenever docling is not importable. The old
    # `-x python3` gate skipped repair forever once the venv directory existed, so a
    # venv left half-installed by an interrupted/failed pip run never recovered on a
    # later boot — the import probe catches that case too.
    if ! "$CORTRIX_OCR_VENV/bin/python3" -c "import docling" >/dev/null 2>&1; then
        echo "[provision] creating parser venv + installing docling/paddleocr"
        echo "            (first run only; ~2GB, may take several minutes)…"
        [ -x "$CORTRIX_OCR_VENV/bin/python3" ] || python3 -m venv "$CORTRIX_OCR_VENV"
        if [ -x "$CORTRIX_OCR_VENV/bin/python3" ]; then
            # DEFECT#8: a single `pip install` does not survive a flaky network.
            # pip's --retries re-downloads each wheel from scratch, so a connection
            # that truncates mid-stream (IncompleteRead) never completes a large
            # wheel (torch ~426MB) regardless of retry count. A persistent wheel
            # cache on the volume lets fully-downloaded wheels accumulate ACROSS
            # invocations, so a bounded outer loop converges (verified: a single
            # call with --retries 15 failed against both PyPI and a mirror; the loop
            # succeeded on attempt 2). The cache also lets container recreates skip
            # already-downloaded wheels.
            export PIP_CACHE_DIR="$CORTRIX_DATA_DIR/cache/pip"
            mkdir -p "$PIP_CACHE_DIR" 2>/dev/null || true
            "$CORTRIX_OCR_VENV/bin/pip" install -q --upgrade pip >/dev/null 2>&1 || true
            _attempt=1
            while [ "$_attempt" -le 8 ]; do
                "$CORTRIX_OCR_VENV/bin/pip" install -q --retries 5 --timeout 120 \
                    -r /app/scripts/requirements-parser.txt && break
                echo "[provision] parser install attempt $_attempt/8 failed (network); retrying with cached wheels…"
                _attempt=$((_attempt + 1))
                sleep 3
            done
            "$CORTRIX_OCR_VENV/bin/python3" -c "import docling" >/dev/null 2>&1 \
                || echo "WARN: parser stack install failed after 8 attempts — PDF/image ingestion off (text formats still work)"
        else
            echo "WARN: parser venv creation failed — PDF/image ingestion off"
        fi
    fi
    # (2b) Pre-warm the docling model cache (HF_HOME) by running a REAL parse of a
    #      tiny image PDF, so the FIRST user upload doesn't pay the one-time HF Hub
    #      download on the hot path and blow the 60s parser timeout (DEFECT#7). A
    #      real DocumentConverter().convert() is used on purpose — download_models()
    #      fetches a different artifact layout than the converter loads, leaving the
    #      runtime still hitting the HF Hub; the real converter populates exactly the
    #      blobs the runtime needs (verified: warm parse ~1.5-3s, 0 HF-hub calls).
    #      Gated on a sentinel so it runs once per volume; failure is non-fatal
    #      (runtime falls back to lazy online download).
    if [ -x "$CORTRIX_OCR_VENV/bin/python3" ] && [ ! -f "$DOCLING_CACHE_DIR/.warmed" ]; then
        echo "[provision] pre-warming docling model cache (real parse of a sample PDF)"
        echo "            (first run only; downloads layout+OCR models, a few minutes)…"
        if "$CORTRIX_OCR_VENV/bin/python3" - <<'PYWARM'
import tempfile, os
from PIL import Image, ImageDraw  # Pillow ships as a docling dependency
img = Image.new("RGB", (640, 200), "white")
ImageDraw.Draw(img).text((24, 90), "Cortrix docling warmup sample 0123456789", fill="black")
sample = os.path.join(tempfile.gettempdir(), "docling_warmup.pdf")
img.save(sample, "PDF", resolution=150.0)
# Same code path as the runtime bridge: default DocumentConverter (layout + OCR).
from docling.document_converter import DocumentConverter
DocumentConverter().convert(sample)
print("docling warmup parse OK")
PYWARM
        then
            touch "$DOCLING_CACHE_DIR/.warmed"
            echo "[provision] docling model cache warm (HF_HOME=$HF_HOME)"
        else
            echo "WARN: docling warm-up failed — first PDF may be slow/time out until cached"
        fi
    fi
    # Once the docling cache is warm, pin the runtime offline so cached-model loads
    # never pay HF Hub online revalidation (rate-limited without a token). Only when
    # the warm-up succeeded — otherwise leave online so the runtime can still fetch
    # lazily rather than failing every parse against an incomplete offline cache.
    if [ -f "$DOCLING_CACHE_DIR/.warmed" ]; then
        export HF_HUB_OFFLINE=1
        export TRANSFORMERS_OFFLINE=1
        echo "[provision] docling runtime pinned offline (cache warm)"
    fi
    # Point the F06 parser at the venv (docling/paddleocr live there). The baked
    # config defaults python_bin to system python3 so the txt/md plain-text path
    # always works (incl. lite); repoint it here only when the venv is present so
    # PDF/image parsing is enabled without breaking text ingestion when it is not.
    if [ -x "$CORTRIX_OCR_VENV/bin/python3" ] && [ -w /app/config/cortrix.yaml ]; then
        sed -i "s|^  python_bin:.*|  python_bin: $CORTRIX_OCR_VENV/bin/python3|" /app/config/cortrix.yaml
        echo "[provision] parser python_bin -> $CORTRIX_OCR_VENV/bin/python3"
    elif [ -x "$CORTRIX_OCR_VENV/bin/python3" ] && \
         ! grep -Eq "^[[:space:]]+python_bin:[[:space:]]*['\"]?$CORTRIX_OCR_VENV/bin/python3['\"]?[[:space:]]*(#.*)?$" /app/config/cortrix.yaml; then
        echo "[provision] WARN: /app/config/cortrix.yaml is read-only and spc.python_bin does not point at the parser venv; PDF and image uploads will fail with CX_ERR_PARSE_FAILED (parser_error names spc.python_bin) until the mounted config sets spc.python_bin to $CORTRIX_OCR_VENV/bin/python3"
    fi
    fi
fi

# DEFECT#8 (b): surface the OCR parser provisioning outcome to /health so a server
# that came up with PDF/image parsing unavailable does not silently report a bare
# "healthy". The server reads CORTRIX_PARSER_STATUS and adds a components.parser
# entry, degrading overall status only when "unavailable". States:
#   disabled    — PROFILE=lite/quickstart, OCR intentionally off (not an error)
#   ok          — the interpreter in spc.python_bin imports docling, OCR ready
#   unavailable — full profile but that interpreter cannot import docling: the
#                 parser stack failed to provision, or a read-only config still
#                 names the system python3 (the alarm)
# Left unset on dev/native runs → the server omits the component (prior behavior).
CORTRIX_PARSER_STATUS="$(/app/scripts/parser-status.sh "$CORTRIX_PROFILE" /app/config/cortrix.yaml)"
export CORTRIX_PARSER_STATUS

# F02 reranker. Non-lite profiles require the pinned real model; lite is the
# only explicit stub profile.
if [ "$CORTRIX_PROFILE" != "lite" ]; then
    export CORTRIX_RERANKER_MODEL_DIR="${CORTRIX_RERANKER_MODEL_DIR:-$CORTRIX_MODELS_DIR/bge-reranker-v2-m3}"
    if [ ! -s "$CORTRIX_RERANKER_MODEL_DIR/model.onnx" ] || \
       [ ! -s "$CORTRIX_RERANKER_MODEL_DIR/tokenizer.json" ]; then
        echo "ERROR: $CORTRIX_PROFILE requires a real reranker model"
        exit 1
    fi
else
    unset CORTRIX_RERANKER_MODEL_DIR
fi

# F39/F37 query-complexity classifier (D3.5 r2 #26): point the server at the
# bind-mounted model dir when present; absent = heuristic fallback by design.
if [ -d "${CORTRIX_QUERY_COMPLEXITY_MODEL_DIR:-/data/models/query-complexity}" ]; then
    export CORTRIX_QUERY_COMPLEXITY_MODEL_DIR="${CORTRIX_QUERY_COMPLEXITY_MODEL_DIR:-/data/models/query-complexity}"
fi

if [ "$CORTRIX_PROFILE" = "quickstart" ]; then
    export CORTRIX_AGENT_ENABLED="${CORTRIX_AGENT_ENABLED:-false}"
    export CORTRIX_QUICKSTART_BOOTSTRAP_ENABLED="${CORTRIX_QUICKSTART_BOOTSTRAP_ENABLED:-true}"
else
    export CORTRIX_AGENT_ENABLED="${CORTRIX_AGENT_ENABLED:-true}"
    export CORTRIX_QUICKSTART_BOOTSTRAP_ENABLED="${CORTRIX_QUICKSTART_BOOTSTRAP_ENABLED:-false}"
fi
case "$CORTRIX_AGENT_ENABLED" in true|false) ;; *)
    echo "ERROR: CORTRIX_AGENT_ENABLED must be true or false"
    exit 1
esac
case "$CORTRIX_QUICKSTART_BOOTSTRAP_ENABLED" in true|false) ;; *)
    echo "ERROR: CORTRIX_QUICKSTART_BOOTSTRAP_ENABLED must be true or false"
    exit 1
esac
export CORTRIX_AGENT_PORT="${CORTRIX_AGENT_PORT:-8000}"
# Same-origin agent surface (F48 P-3): the C++ server reverse-proxies
# /api/v1/agent/* and /agent/* to the cortrix-agent service.
if [ "$CORTRIX_AGENT_ENABLED" = "true" ]; then
    export CORTRIX_AGENT_BASE_URL="${CORTRIX_AGENT_BASE_URL:-http://127.0.0.1:${CORTRIX_AGENT_PORT}}"
else
    unset CORTRIX_AGENT_BASE_URL
fi

if [ "$CORTRIX_QUICKSTART_BOOTSTRAP_ENABLED" = "true" ]; then
    export CORTRIX_QUICKSTART_READY_FILE="${CORTRIX_QUICKSTART_READY_FILE:-$CORTRIX_DATA_DIR/quickstart/ready.json}"
    mkdir -p "$(dirname "$CORTRIX_QUICKSTART_READY_FILE")"
    rm -f "$CORTRIX_QUICKSTART_READY_FILE"
else
    unset CORTRIX_QUICKSTART_READY_FILE
fi


# ---------- 2. Pre-flight checks ----------

# 2a. Data directory writable?
if [ ! -d "$CORTRIX_DATA_DIR" ] || [ ! -w "$CORTRIX_DATA_DIR" ]; then
    echo "ERROR: $CORTRIX_DATA_DIR is not writable."
    echo "  Mount a volume:  docker run -v /host/path:/data ..."
    exit 1
fi

# 2b. LLM contract
if [ "$CORTRIX_LLM_ENABLED" = "true" ] && [ -z "$CORTRIX_LLM_API_KEY" ]; then
    echo "WARN: CORTRIX_LLM_API_KEY is not set — LLM features will be unavailable."
elif [ "$CORTRIX_LLM_ENABLED" = "false" ]; then
    echo "[llm] disabled; no provider key or LLM endpoint is configured"
fi

# 2c. Core binary
if [ ! -x "/app/cortrix_server" ]; then
    echo "ERROR: /app/cortrix_server not found or not executable."
    exit 1
fi


# ---------- 3. Data directory init ----------
mkdir -p "$CORTRIX_DATA_DIR/blobs" \
         "$CORTRIX_DATA_DIR/p-hnsw" \
         "$CORTRIX_DATA_DIR/p-hnsw/wal" \
         "$CORTRIX_DATA_DIR/logs" 2>/dev/null || true

# First-run DB will be created by cortrix_server on startup

# ---------- 4. Print config summary ----------
echo ""
echo "Configuration:"
echo "  Data Dir ......  $CORTRIX_DATA_DIR"
echo "  HTTP Port .....  $CORTRIX_HTTP_PORT"
echo "  Log Level .....  $CORTRIX_LOG_LEVEL"
echo "  Profile .......  $CORTRIX_PROFILE"
echo "  Source Rev ....  ${CORTRIX_SOURCE_REVISION:-local-source}"
echo "  LLM Enabled ...  $CORTRIX_LLM_ENABLED"
echo "  Embedding .....  $CORTRIX_EMBEDDING_MODEL (${CORTRIX_EMBEDDING_EXECUTION_PROVIDER:-${CORTRIX_EMBEDDING_DEVICE:-auto}})"
echo "  Reranker EP ...  ${CORTRIX_RERANKER_EXECUTION_PROVIDER:-auto}"
echo "  ONNX Flavor ...  ${CORTRIX_ONNX_RUNTIME_FLAVOR:-cpu}"
echo "  SPC Workers ...  $CORTRIX_SPC_WORKERS"
echo "  Web UI ........  $CORTRIX_WEB_UI_ENABLED"
echo "  Agent .........  $CORTRIX_AGENT_ENABLED (port $CORTRIX_AGENT_PORT)"
echo "  Demo Bootstrap   $CORTRIX_QUICKSTART_BOOTSTRAP_ENABLED"
echo "  Memory ........  $CORTRIX_ENABLE_MEMORY"
echo ""

# ---------- 5. Dispatch ----------
case "${1:-start}" in
    start)
        echo "Starting services via supervisord …"
        exec /usr/bin/supervisord -n -c /etc/supervisor/conf.d/cortrix.conf
        ;;
    healthcheck)
        exec /app/healthcheck.sh
        ;;
    shell)
        exec /bin/bash
        ;;
    *)
        exec "$@"
        ;;
esac
