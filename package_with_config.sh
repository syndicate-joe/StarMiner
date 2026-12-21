#!/usr/bin/env bash
set -euo pipefail

show_help() {
    cat <<EOF
Usage:
  $0 [--fullclean|--rebuild] [--lt-upgrade] --all <target[,target...]> [nvs_size]
  $0 [--fullclean|--rebuild] [--lt-upgrade] [--debug|--release] [--factory|--non-factory] <config.cvs|config.csv> <output.bin> [nvs_size]
  $0 [--fullclean|--rebuild] [--lt-upgrade] [--debug|--release] [--factory|--non-factory] <target[,target...]> [nvs_size]
  $0 [--fullclean|--rebuild] --efuse-backfill-only <output.bin>
  $0 --dev-build <target>
  $0 --dev-flash <target> [port]
  $0 --dev-monitor <target> [port]
  $0 --dev-flash-monitor <target> [port]
  $0 --dev-build-flash-monitor <target> [port]

Example:
  $0 --factory config-601.cvs esp-miner-app-601.bin
  $0 --non-factory config-601.cvs esp-miner-app-601.bin
  $0 --factory config-601.cvs esp-miner-app-601.bin 0x6000
  $0 --factory --fullclean config-601.cvs esp-miner-app-601.bin
  $0 --non-factory --rebuild config-601.cvs esp-miner-app-601.bin
  $0 --release --factory config-601.cvs esp-miner-app-601.bin
  $0 --release --non-factory --lt-upgrade 601,601x,601a
  $0 --debug --non-factory 601,601x,601a
  $0 --all --lt-upgrade 601,601x,601a
  $0 --all --rebuild 601,601x,601a
  $0 --factory --fullclean 601,601x,601a
  $0 --non-factory --rebuild 601,601x,601a
  $0 --factory 601,601x,601a 0x6000
  $0 --dev-flash-monitor 601 /dev/tty.usbmodem*
  $0 --dev-flash-monitor 601x /dev/tty.usbmodem*
  $0 --dev-flash-monitor 601a /dev/tty.usbmodem*
  $0 --dev-build-flash-monitor 601 /dev/tty.usbmodem*
  $0 --efuse-backfill-only esp-miner-efuse-backfill.bin
  $0 --efuse-backfill-only --rebuild esp-miner-efuse-backfill.bin

What it does:
  1) By default, reuse existing shared firmware artifacts when available
  2) Rebuild firmware automatically when artifacts are missing
  3) If --rebuild is given, rebuild shared firmware artifacts without fullclean
  4) If --fullclean is given, run idf.py fullclean and rebuild everything
  5) If --factory is given, use selftest,data,u16,1 for generated config.bin
  6) If --non-factory is given, use selftest,data,u16,0 for generated config.bin
  7) Source config file(s) are not modified; packaging uses temporary copies
  8) Generate config.bin from given config file(s)
  9) Merge binaries with config into output bin(s)
  10) If --efuse-backfill-only is given, build a dedicated recovery app that
      backfills SN into eFuse, then enters factory test and waits at WAIT_SIGNAL,
      and outputs esp-miner.bin only
  11) If --debug or --release is given, build with a dedicated build directory
      and a temporary sdkconfig overlay for log levels:
        --debug   -> CONFIG_LOG_DEFAULT/MAXIMUM_LEVEL=INFO
        --release -> CONFIG_LOG_DEFAULT/MAXIMUM_LEVEL=WARN
  12) The global TLS bundle always appends every certificate under main/certs/
      to the default public certificate authorities.
  13) If --all is given (batch target mode only), package all four combinations:
      debug/release x factory/non-factory
  14) If --lt-upgrade is given, also generate LT OTA packages from the
      freshly written OTA sources for the selected target(s)
  15) If --dev-* is given, build/flash/monitor a single target from a
      persistent debug build directory: build/debug-<target>/

Batch target mode:
  - Input like "601,601x,601a" maps to config-601.cvs, config-601x.cvs, and config-601a.cvs
  - Output names are generated as <target>.<factory|nofactory>[.<debug|release>].<git-tag>.bin
  - Outputs are written under firmware/<profile>/<factory-mode>/
  - OTA source files are written under firmware/<profile>/<factory-mode>/ota/
  - Targets 601 and 601x disable CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED
  - Target 601a enables CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED and uses ADC only
    to select the runtime 5V/12V input power profile
EOF
}

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
    show_help
    exit 0
fi

DO_FULLCLEAN=0
DO_REBUILD=0
FACTORY_MODE=""
EFUSE_BACKFILL_ONLY=0
BUILD_PROFILE=""
ALL_VARIANTS=0
LT_UPGRADE=0
DEV_ACTION=""
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SCRIPT_PATH="${SCRIPT_DIR}/$(basename "${BASH_SOURCE[0]}")"

cd "$SCRIPT_DIR"

while [[ $# -gt 0 ]]; do
    case "${1:-}" in
        --fullclean)
            DO_FULLCLEAN=1
            shift
            ;;
        --rebuild)
            DO_REBUILD=1
            shift
            ;;
        --debug)
            if [[ -n "$BUILD_PROFILE" && "$BUILD_PROFILE" != "debug" ]]; then
                echo "ERROR: use only one of --debug or --release"
                exit 1
            fi
            BUILD_PROFILE="debug"
            shift
            ;;
        --release)
            if [[ -n "$BUILD_PROFILE" && "$BUILD_PROFILE" != "release" ]]; then
                echo "ERROR: use only one of --debug or --release"
                exit 1
            fi
            BUILD_PROFILE="release"
            shift
            ;;
        --factory)
            if [[ -n "$FACTORY_MODE" && "$FACTORY_MODE" != "factory" ]]; then
                echo "ERROR: use only one of --factory or --non-factory"
                exit 1
            fi
            FACTORY_MODE="factory"
            shift
            ;;
        --non-factory)
            if [[ -n "$FACTORY_MODE" && "$FACTORY_MODE" != "non-factory" ]]; then
                echo "ERROR: use only one of --factory or --non-factory"
                exit 1
            fi
            FACTORY_MODE="non-factory"
            shift
            ;;
        --efuse-backfill-only)
            EFUSE_BACKFILL_ONLY=1
            shift
            ;;
        --all)
            ALL_VARIANTS=1
            shift
            ;;
        --lt-upgrade)
            LT_UPGRADE=1
            shift
            ;;
        --dev-build)
            if [[ -n "$DEV_ACTION" ]]; then
                echo "ERROR: use only one --dev-* action"
                exit 1
            fi
            DEV_ACTION="build"
            shift
            ;;
        --dev-flash)
            if [[ -n "$DEV_ACTION" ]]; then
                echo "ERROR: use only one --dev-* action"
                exit 1
            fi
            DEV_ACTION="flash"
            shift
            ;;
        --dev-monitor)
            if [[ -n "$DEV_ACTION" ]]; then
                echo "ERROR: use only one --dev-* action"
                exit 1
            fi
            DEV_ACTION="monitor"
            shift
            ;;
        --dev-flash-monitor|--dev-build-flash-monitor)
            if [[ -n "$DEV_ACTION" ]]; then
                echo "ERROR: use only one --dev-* action"
                exit 1
            fi
            DEV_ACTION="flash-monitor"
            shift
            ;;
        *)
            break
            ;;
    esac
done

if [[ "$DO_FULLCLEAN" -eq 1 && "$DO_REBUILD" -eq 1 ]]; then
    echo "ERROR: use only one of --fullclean or --rebuild"
    exit 1
fi

if [[ "$EFUSE_BACKFILL_ONLY" -eq 1 && -n "$FACTORY_MODE" ]]; then
    echo "ERROR: --efuse-backfill-only cannot be used with --factory or --non-factory"
    exit 1
fi

if [[ "$ALL_VARIANTS" -eq 1 && "$EFUSE_BACKFILL_ONLY" -eq 1 ]]; then
    echo "ERROR: --all cannot be used with --efuse-backfill-only"
    exit 1
fi

if [[ "$EFUSE_BACKFILL_ONLY" -eq 1 && "$LT_UPGRADE" -eq 1 ]]; then
    echo "ERROR: --lt-upgrade cannot be used with --efuse-backfill-only"
    exit 1
fi

if [[ -n "$DEV_ACTION" ]]; then
    if [[ "$EFUSE_BACKFILL_ONLY" -eq 1 || "$ALL_VARIANTS" -eq 1 || "$LT_UPGRADE" -eq 1 || -n "$BUILD_PROFILE" || -n "$FACTORY_MODE" ]]; then
        echo "ERROR: --dev-* cannot be combined with --efuse-backfill-only/--all/--lt-upgrade/--debug/--release/--factory/--non-factory"
        exit 1
    fi
fi

if [[ "$ALL_VARIANTS" -eq 1 && -n "$FACTORY_MODE" ]]; then
    echo "ERROR: --all cannot be used with --factory or --non-factory"
    exit 1
fi

if [[ "$ALL_VARIANTS" -eq 1 && -n "$BUILD_PROFILE" ]]; then
    echo "ERROR: --all cannot be used with --debug or --release"
    exit 1
fi

if [[ "$EFUSE_BACKFILL_ONLY" -eq 0 && "$ALL_VARIANTS" -eq 0 && -z "$FACTORY_MODE" && -z "$DEV_ACTION" ]]; then
    echo "ERROR: use either --factory or --non-factory"
    exit 1
fi

target_from_config_path() {
    local config_path="$1"
    local base
    base="$(basename "$config_path")"

    if [[ "$base" =~ ^config-([^.]+)\.(cvs|csv)$ ]]; then
        printf '%s\n' "${BASH_REMATCH[1]}"
        return 0
    fi

    return 1
}

run_lt_upgrade_package() {
    local target="$1"
    local build_profile="$2"
    local factory_mode="$3"
    local factory_dir_name="nofactory"

    if [[ "$factory_mode" == "factory" ]]; then
        factory_dir_name="factory"
    elif [[ "$factory_mode" == "nofactory" ]]; then
        factory_dir_name="nofactory"
    elif [[ "$factory_mode" == "non-factory" ]]; then
        factory_dir_name="nofactory"
    fi

    local hw_version="${HW_VERSION:-${target:-601}}"
    local project_name="${PROJECT_NAME:-LT}"
    local product_name="${PRODUCT_NAME:-001}"
    local sdk_version="${SDK_VERSION:-v5.5.2}"
    local app_version="${APP_VERSION:-$(git -C "$SCRIPT_DIR" describe --tags --always 2>/dev/null || echo V1.0.0-alpha.01)}"
    local build_time="${BUILD_TIME:-$(date +%Y%m%d)-000000}"

    local base_firmware_dir="${FIRMWARE_OUTPUT_DIR}"
    base_firmware_dir="${base_firmware_dir}/${build_profile}/${factory_dir_name}"

    local ota_src_dir="${OTA_SRC_DIR:-${base_firmware_dir}/ota}"
    local bin_src="${BIN_SRC:-${ota_src_dir}/esp-miner.bin}"
    local www_src="${WWW_SRC:-${ota_src_dir}/www.bin}"

    local param_src_default="${SCRIPT_DIR}/ota_settings_${hw_version}.param"
    if [[ ! -f "$param_src_default" ]]; then
        param_src_default="${SCRIPT_DIR}/ota_settings_601.param"
    fi
    local param_src="${PARAM_SRC:-${param_src_default}}"

    local out_dir="${OUT_DIR:-${base_firmware_dir}/lt_upgrade_packages}"
    mkdir -p "${out_dir}"

    local base_name="${project_name}_${product_name}_${hw_version}_${sdk_version}_${app_version}_${build_time}_ota.tar.gz"
    local bundle_out="${out_dir}/${base_name}"
    local bin_out="${out_dir}/${base_name}.bin"
    local www_out="${out_dir}/${base_name}.www"
    local param_out="${out_dir}/${base_name}.param"

    for f in "${bin_src}" "${www_src}" "${param_src}"; do
        if [[ ! -f "${f}" ]]; then
            echo "ERROR: LT upgrade source file not found: ${f}"
            exit 1
        fi
    done

    cp -f "${bin_src}" "${bin_out}"
    cp -f "${www_src}" "${www_out}"

    python3 - "${www_src}" "${bin_src}" "${bundle_out}" <<'PY'
import hashlib
import struct
import sys

www_src, bin_src, out_path = sys.argv[1:4]
with open(www_src, "rb") as f:
    www = f.read()
with open(bin_src, "rb") as f:
    app = f.read()

header = struct.pack(
    "<II16s16s",
    len(www),
    len(app),
    hashlib.md5(www).digest(),
    hashlib.md5(app).digest(),
)
if len(header) != 40:
    raise SystemExit("invalid LT bundle header size")
with open(out_path, "wb") as f:
    f.write(header)
    f.write(www)
    f.write(app)
PY
    cp -f "${param_src}" "${param_out}"

    echo "      LT upgrade packages created:"
    echo "        ${bundle_out}"
    echo "        ${bin_out}"
    echo "        ${www_out}"
    echo "        ${param_out}"
}

CONFIG_FILE=""
OUTPUT_BIN=""
NVS_SIZE="0x6000"
MODE=""
TARGET_LIST=()

DEV_TARGET=""
DEV_PORT="/dev/tty.usbmodem*"

if [[ -n "$DEV_ACTION" ]]; then
    MODE="dev"
    if [[ $# -lt 1 || $# -gt 2 ]]; then
        echo "ERROR: invalid arguments"
        show_help
        exit 1
    fi
    DEV_TARGET="${1//[[:space:]]/}"
    DEV_PORT="${2:-/dev/tty.usbmodem*}"
    if [[ -z "$DEV_TARGET" ]]; then
        echo "ERROR: empty dev target"
        exit 2
    fi
    if [[ ! -f "config-${DEV_TARGET}.cvs" && ! -f "config-${DEV_TARGET}.csv" ]]; then
        echo "ERROR: config file not found for target '$DEV_TARGET' (expected config-${DEV_TARGET}.cvs or config-${DEV_TARGET}.csv)"
        exit 7
    fi
elif [[ "$EFUSE_BACKFILL_ONLY" -eq 1 ]]; then
    MODE="efuse_backfill"
    if [[ $# -ne 1 ]]; then
        echo "ERROR: invalid arguments"
        show_help
        exit 1
    fi

    OUTPUT_BIN="$1"
else
    if [[ $# -lt 1 || $# -gt 3 ]]; then
        echo "ERROR: invalid arguments"
        show_help
        exit 1
    fi

    INPUT_ARG="$1"

    if [[ "$INPUT_ARG" == *.cvs || "$INPUT_ARG" == *.csv ]]; then
        MODE="single"
        if [[ $# -lt 2 || $# -gt 3 ]]; then
            echo "ERROR: invalid arguments"
            show_help
            exit 1
        fi

        CONFIG_FILE="$1"
        OUTPUT_BIN="$2"
        NVS_SIZE="${3:-0x6000}"

        if [[ ! -f "$CONFIG_FILE" ]]; then
            echo "ERROR: config file not found: $CONFIG_FILE"
            exit 2
        fi
    else
        MODE="batch"
        if [[ $# -lt 1 || $# -gt 2 ]]; then
            echo "ERROR: invalid arguments"
            show_help
            exit 1
        fi

        NVS_SIZE="${2:-0x6000}"
        IFS=',' read -r -a TARGET_LIST <<< "$INPUT_ARG"
        if [[ "${#TARGET_LIST[@]}" -eq 0 ]]; then
            echo "ERROR: no targets provided"
            exit 2
        fi
    fi
fi

if [[ "$ALL_VARIANTS" -eq 1 ]]; then
    if [[ "$MODE" != "batch" ]]; then
        echo "ERROR: --all is only supported in batch target mode"
        exit 1
    fi

    echo "[all] Packaging debug/release x factory/non-factory for targets: ${TARGET_LIST[*]}"
    for profile in debug release; do
        recursive_args=()
        if [[ "$DO_FULLCLEAN" -eq 1 ]]; then
            recursive_args+=("--fullclean")
        elif [[ "$DO_REBUILD" -eq 1 ]]; then
            recursive_args+=("--rebuild")
        fi

        if [[ "$LT_UPGRADE" -eq 1 ]]; then
            recursive_args+=("--lt-upgrade")
        fi

        "$SCRIPT_PATH" "${recursive_args[@]}" "--${profile}" --factory "$INPUT_ARG" "$NVS_SIZE"
        "$SCRIPT_PATH" "${recursive_args[@]}" "--${profile}" --non-factory "$INPUT_ARG" "$NVS_SIZE"
    done
    exit 0
fi

if [[ -z "${IDF_PATH:-}" ]]; then
    echo "ERROR: IDF_PATH is not set. Please run 'source export.sh' from ESP-IDF first."
    exit 3
fi

if [[ -f "$IDF_PATH/export.sh" ]]; then
    # shellcheck disable=SC1090
    source "$IDF_PATH/export.sh" >/dev/null
fi

NVS_GEN="$IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py"
if [[ ! -f "$NVS_GEN" ]]; then
    echo "ERROR: nvs_partition_gen.py not found at: $NVS_GEN"
    exit 4
fi

IDF_PY="$IDF_PATH/tools/idf.py"
if [[ ! -f "$IDF_PY" ]]; then
    echo "ERROR: idf.py not found at: $IDF_PY"
    exit 4
fi

IDF_PYTHON=""

if [[ -n "${IDF_PYTHON_ENV_PATH:-}" ]]; then
    if [[ -f "$IDF_PYTHON_ENV_PATH" && -x "$IDF_PYTHON_ENV_PATH" ]]; then
        IDF_PYTHON="$IDF_PYTHON_ENV_PATH"
    elif [[ -f "$IDF_PYTHON_ENV_PATH/bin/python" && -x "$IDF_PYTHON_ENV_PATH/bin/python" ]]; then
        IDF_PYTHON="$IDF_PYTHON_ENV_PATH/bin/python"
    elif [[ -f "$IDF_PYTHON_ENV_PATH/python" && -x "$IDF_PYTHON_ENV_PATH/python" ]]; then
        IDF_PYTHON="$IDF_PYTHON_ENV_PATH/python"
    fi
fi

if [[ -z "$IDF_PYTHON" ]]; then
    while IFS= read -r candidate; do
        if [[ -x "$candidate" ]]; then
            IDF_PYTHON="$candidate"
            break
        fi
    done < <(find "$IDF_PATH/python_env" "$(dirname "$IDF_PATH")/python_env" -path '*/bin/python' -type f 2>/dev/null | sort)
fi

if [[ -z "$IDF_PYTHON" ]]; then
    IDF_PYTHON="$(command -v python3 || command -v python || true)"
fi

if [[ -z "$IDF_PYTHON" || ! -x "$IDF_PYTHON" ]]; then
    echo "ERROR: unable to locate an ESP-IDF Python interpreter"
    exit 5
fi

export PATH="$(dirname "$IDF_PYTHON"):$PATH"

run_idf() {
    "$IDF_PYTHON" "$IDF_PY" "$@"
}

run_fullclean_for_build_dir() {
    local build_dir="$1"
    local sdkconfig_path="${2:-}"

    if [[ ! -d "$build_dir" ]]; then
        echo "      Skipping fullclean for $build_dir (build directory does not exist yet)"
        return 0
    fi

    if [[ ! -f "$build_dir/CMakeCache.txt" && ! -f "$build_dir/build.ninja" ]]; then
        echo "      Removing non-CMake build directory $build_dir"
        rm -rf "$build_dir"
        return 0
    fi

    if [[ -n "$sdkconfig_path" ]]; then
        run_idf -B "$build_dir" -D SDKCONFIG="$sdkconfig_path" fullclean
    else
        run_idf -B "$build_dir" fullclean
    fi
}

run_reconfigure_for_build_dir() {
    local build_dir="$1"
    local sdkconfig_path="${2:-}"
    local sdkconfig_defaults_path="${3:-}"

    if [[ ! -d "$build_dir" ]]; then
        return 0
    fi

    if [[ -n "$sdkconfig_path" && -n "$sdkconfig_defaults_path" ]]; then
        run_idf -B "$build_dir" -D SDKCONFIG="$sdkconfig_path" -D SDKCONFIG_DEFAULTS="$sdkconfig_defaults_path" reconfigure
    elif [[ -n "$sdkconfig_path" ]]; then
        run_idf -B "$build_dir" -D SDKCONFIG="$sdkconfig_path" reconfigure
    elif [[ -n "$sdkconfig_defaults_path" ]]; then
        run_idf -B "$build_dir" -D SDKCONFIG_DEFAULTS="$sdkconfig_defaults_path" reconfigure
    else
        run_idf -B "$build_dir" reconfigure
    fi
}

absolute_path() {
    local path="$1"
    local dir
    local base

    dir="$(dirname "$path")"
    base="$(basename "$path")"
    if [[ -d "$dir" ]]; then
        printf '%s/%s\n' "$(cd "$dir" && pwd)" "$base"
    else
        printf '%s\n' "$path"
    fi
}

cmake_cache_has_value() {
    local cache="$1"
    local key="$2"
    local value="$3"
    local abs_value

    abs_value="$(absolute_path "$value")"
    awk -F= -v key="$key" -v value="$value" -v abs_value="$abs_value" '
        index($1, key ":") == 1 && ($2 == value || $2 == abs_value) { found = 1 }
        END { exit found ? 0 : 1 }
    ' "$cache"
}

dev_configure_needed() {
    local build_dir="$1"
    local sdkconfig_path="$2"
    local sdkconfig_defaults_path="$3"
    local cache="${build_dir}/CMakeCache.txt"

    [[ -f "$cache" ]] || return 0
    [[ -f "${build_dir}/build.ninja" ]] || return 0
    grep -Fq "IDF_TARGET:STRING=esp32s3" "$cache" || return 0
    cmake_cache_has_value "$cache" "SDKCONFIG" "$sdkconfig_path" || return 0
    cmake_cache_has_value "$cache" "SDKCONFIG_DEFAULTS" "$sdkconfig_defaults_path" || return 0
    return 1
}

configure_dev_build_dir_if_needed() {
    if dev_configure_needed "$BUILD_DIR" "$SDKCONFIG_PATH" "$TMP_SDKCONFIG_DEFAULTS"; then
        run_idf -B "$BUILD_DIR" -D SDKCONFIG="$SDKCONFIG_PATH" -D SDKCONFIG_DEFAULTS="$TMP_SDKCONFIG_DEFAULTS" set-target esp32s3
    else
        echo "      Reusing existing CMake configuration for ${BUILD_DIR}"
    fi
}

run_build_for_build_dir() {
    if [[ -n "$SDKCONFIG_PATH" ]]; then
        run_idf -B "$BUILD_DIR" -D SDKCONFIG="$SDKCONFIG_PATH" -D SDKCONFIG_DEFAULTS="$TMP_SDKCONFIG_DEFAULTS" build
    else
        run_idf -B "$BUILD_DIR" build
    fi
}

build_uses_stale_efuse_defaults() {
    if [[ ! -f "build/default/CMakeCache.txt" ]]; then
        return 1
    fi

    grep -q "sdkconfig.efuse_backfill.defaults" "build/default/CMakeCache.txt"
}

set_selftest_value_in_config() {
    local config_path="$1"
    local selftest_value="$2"
    local output_path="$3"

    awk -F',' -v OFS=',' -v selftest_value="$selftest_value" '
        BEGIN {
            updated = 0
        }
        function write_tuning_defaults() {
            if (!seen["vt_max_mv"]) print "vt_max_mv", "data", "u16", 1200
            if (!seen["ft_vt_max_mv"]) print "ft_vt_max_mv", "data", "u16", 1200
            if (!seen["ft2_vt_max_mv"]) print "ft2_vt_max_mv", "data", "u16", 1200
        }
        $2 == "namespace" {
            if (main_namespace) write_tuning_defaults()
            main_namespace = ($1 == "main")
        }
        main_namespace && $2 == "data" {
            seen[$1] = 1
        }
        $1 == "selftest" {
            $2 = "data"
            $3 = "u16"
            $4 = selftest_value
            updated = 1
        }
        {
            print
        }
        END {
            if (main_namespace) write_tuning_defaults()
            if (!updated) {
                print "selftest", "data", "u16", selftest_value
            }
        }
    ' "$config_path" > "$output_path"
}

prepare_efuse_backfill_sdkconfig_defaults() {
    local output_path="$1"

    {
        if [[ -f sdkconfig ]]; then
            cat sdkconfig
        else
            cat sdkconfig.defaults
        fi
        printf '\nCONFIG_EFUSE_BACKFILL_ONLY=y\n'
    } > "$output_path"
}

prepare_package_sdkconfig_defaults() {
    local output_path="$1"
    local build_profile="$2"
    local board_adc_detect_enabled="${3:-n}"
    local tmp_path="${output_path}.tmp.$$"

    {
        if [[ -f sdkconfig ]]; then
            cat sdkconfig
        else
            cat sdkconfig.defaults
        fi

        if [[ "$build_profile" == "debug" ]]; then
            printf '\n# Debug log profile generated by package_with_config.sh\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_NONE is not set\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_ERROR is not set\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_WARN is not set\n'
            printf 'CONFIG_LOG_DEFAULT_LEVEL_INFO=y\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_DEBUG is not set\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_VERBOSE is not set\n'
            printf 'CONFIG_LOG_DEFAULT_LEVEL=3\n'
            printf '# CONFIG_LOG_MAXIMUM_LEVEL_DEBUG is not set\n'
            printf '# CONFIG_LOG_MAXIMUM_LEVEL_VERBOSE is not set\n'
            printf 'CONFIG_LOG_MAXIMUM_LEVEL=3\n'
        elif [[ "$build_profile" == "release" ]]; then
            printf '\n# Release log profile generated by package_with_config.sh\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_NONE is not set\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_ERROR is not set\n'
            printf 'CONFIG_LOG_DEFAULT_LEVEL_WARN=y\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_INFO is not set\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_DEBUG is not set\n'
            printf '# CONFIG_LOG_DEFAULT_LEVEL_VERBOSE is not set\n'
            printf 'CONFIG_LOG_DEFAULT_LEVEL=2\n'
            printf '# CONFIG_LOG_MAXIMUM_LEVEL_DEBUG is not set\n'
            printf '# CONFIG_LOG_MAXIMUM_LEVEL_VERBOSE is not set\n'
            printf 'CONFIG_LOG_MAXIMUM_LEVEL=2\n'
        fi

        printf '\n# Board power input ADC detect profile generated by package_with_config.sh\n'
        if [[ "$board_adc_detect_enabled" == "y" ]]; then
            printf 'CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED=y\n'
        else
            printf '# CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED is not set\n'
        fi

    } > "$tmp_path"

    if [[ -f "$output_path" ]] && cmp -s "$tmp_path" "$output_path"; then
        rm -f "$tmp_path"
    else
        mv "$tmp_path" "$output_path"
    fi
}

target_board_adc_detect_enabled() {
    local target="$1"

    if [[ "$target" == "601a" ]]; then
        printf 'y\n'
    else
        printf 'n\n'
    fi
}

configure_package_build_for_target() {
    local target="${1:-}"
    local build_suffix
    local board_adc_detect_enabled

    PROFILE_NAME_SUFFIX=""
    if [[ -n "$BUILD_PROFILE" ]]; then
        PROFILE_NAME_SUFFIX=".$BUILD_PROFILE"
    fi

    if [[ -n "$target" ]]; then
        build_suffix="package-${BUILD_PROFILE:-default}-${target}"
        BUILD_DIR="build/${build_suffix}"
        SDKCONFIG_PATH="${BUILD_DIR}/sdkconfig"
        TMP_SDKCONFIG_DEFAULTS="$TMP_CONFIG_DIR/sdkconfig.${build_suffix}.defaults"
        board_adc_detect_enabled="$(target_board_adc_detect_enabled "$target")"
        prepare_package_sdkconfig_defaults "$TMP_SDKCONFIG_DEFAULTS" "$BUILD_PROFILE" "$board_adc_detect_enabled"
        echo "      Build config for target ${target}: build_dir=${BUILD_DIR} board_adc_detect=${board_adc_detect_enabled}"
    elif [[ -n "$BUILD_PROFILE" ]]; then
        build_suffix="$BUILD_PROFILE"
        BUILD_DIR="build/${build_suffix}"
        SDKCONFIG_PATH="${BUILD_DIR}/sdkconfig"
        TMP_SDKCONFIG_DEFAULTS="$TMP_CONFIG_DIR/sdkconfig.${build_suffix}.defaults"
        prepare_package_sdkconfig_defaults "$TMP_SDKCONFIG_DEFAULTS" "$BUILD_PROFILE" "n"
    else
        BUILD_DIR="build/default"
        SDKCONFIG_PATH=""
        TMP_SDKCONFIG_DEFAULTS="$TMP_CONFIG_DIR/sdkconfig.default.defaults"
    fi
}

build_current_firmware_artifacts() {
    local label="$1"
    local required_artifacts=(
        "${BUILD_DIR}/bootloader/bootloader.bin"
        "${BUILD_DIR}/partition_table/partition-table.bin"
        "${BUILD_DIR}/esp-miner.bin"
        "${BUILD_DIR}/www.bin"
        "${BUILD_DIR}/ota_data_initial.bin"
    )
    local missing_artifacts=()

    for artifact in "${required_artifacts[@]}"; do
        if [[ ! -f "$artifact" ]]; then
            missing_artifacts+=("$artifact")
        fi
    done

    if [[ "$DO_FULLCLEAN" -eq 1 ]]; then
        echo "${label} Running fullclean for ${BUILD_DIR}..."
        run_fullclean_for_build_dir "$BUILD_DIR" "$SDKCONFIG_PATH"
        echo "${label} Building firmware after fullclean..."
        run_build_for_build_dir
    elif [[ "$DO_REBUILD" -eq 1 ]]; then
        echo "${label} Refreshing build configuration for rebuild..."
        run_reconfigure_for_build_dir "$BUILD_DIR" "$SDKCONFIG_PATH" "$TMP_SDKCONFIG_DEFAULTS"
        echo "${label} Cleaning firmware targets for rebuild..."
        if [[ -f "$BUILD_DIR/build.ninja" ]]; then
            ninja -C "$BUILD_DIR" -t clean app spiffs_www_bin >/dev/null
        fi
        echo "${label} Rebuilding firmware artifacts..."
        run_build_for_build_dir
    elif [[ "${#missing_artifacts[@]}" -gt 0 ]]; then
        echo "${label} Missing firmware artifacts, building..."
        printf '      %s\n' "${missing_artifacts[@]}"
        run_build_for_build_dir
    else
        echo "${label} Reusing firmware artifacts from ${BUILD_DIR}"
    fi
}

configure_dev_build_for_target() {
    local target="$1"
    local board_adc_detect_enabled

    BUILD_DIR="build/debug-${target}"
    SDKCONFIG_PATH="${BUILD_DIR}/sdkconfig"
    TMP_SDKCONFIG_DEFAULTS="build/dev-sdkconfig-defaults/sdkconfig.dev-${target}.defaults"
    board_adc_detect_enabled="$(target_board_adc_detect_enabled "$target")"

    mkdir -p "$(dirname "$TMP_SDKCONFIG_DEFAULTS")"
    prepare_package_sdkconfig_defaults "$TMP_SDKCONFIG_DEFAULTS" "debug" "$board_adc_detect_enabled"
    echo "      Dev build config for target ${target}: build_dir=${BUILD_DIR} board_adc_detect=${board_adc_detect_enabled}"
}

run_dev_action() {
    local action="$1"
    local target="$2"
    local port="$3"

    configure_dev_build_for_target "$target"

    if [[ "$action" == "monitor" ]]; then
        local monitor_build_dir="$BUILD_DIR"
        local package_debug_build_dir="build/package-debug-${target}"
        if [[ ! -f "$monitor_build_dir/esp-miner.elf" && -f "$package_debug_build_dir/esp-miner.elf" ]]; then
            monitor_build_dir="$package_debug_build_dir"
        fi

        if [[ ! -f "$monitor_build_dir/esp-miner.elf" ]]; then
            echo "ERROR: dev monitor requires an existing build at $BUILD_DIR/esp-miner.elf"
            echo "       Fallback checked: $package_debug_build_dir/esp-miner.elf"
            echo "       Run: $0 --dev-build $target"
            echo "       Or:  $0 --dev-flash-monitor $target ${port}"
            exit 1
        fi
        echo "      Monitoring dev firmware for ${target} from ${monitor_build_dir} (no build)"
        run_idf -B "$monitor_build_dir" monitor -p ${port}
        return
    fi

    if [[ "$DO_FULLCLEAN" -eq 1 ]]; then
        run_fullclean_for_build_dir "$BUILD_DIR" "$SDKCONFIG_PATH"
        configure_dev_build_for_target "$target"
    fi

    if dev_configure_needed "$BUILD_DIR" "$SDKCONFIG_PATH" "$TMP_SDKCONFIG_DEFAULTS" &&
        [[ -d "$BUILD_DIR" && ! -f "$BUILD_DIR/CMakeCache.txt" && ! -f "$BUILD_DIR/build.ninja" ]]; then
        echo "      Removing non-CMake build directory $BUILD_DIR before set-target"
        rm -rf "$BUILD_DIR"
        configure_dev_build_for_target "$target"
    fi

    configure_dev_build_dir_if_needed

    if [[ "$DO_REBUILD" -eq 1 && -f "$BUILD_DIR/build.ninja" ]]; then
        echo "      Cleaning firmware targets for ${BUILD_DIR}"
        ninja -C "$BUILD_DIR" -t clean app spiffs_www_bin >/dev/null
    fi

    echo "      Building dev firmware for ${target} (incremental)"
    run_idf -B "$BUILD_DIR" -D SDKCONFIG="$SDKCONFIG_PATH" -D SDKCONFIG_DEFAULTS="$TMP_SDKCONFIG_DEFAULTS" build

    case "$action" in
        build)
            ;;
        flash)
            run_idf -B "$BUILD_DIR" flash -p ${port}
            ;;
        flash-monitor)
            run_idf -B "$BUILD_DIR" flash -p ${port}
            run_idf -B "$BUILD_DIR" monitor -p ${port}
            ;;
        *)
            echo "ERROR: unsupported dev action: $action"
            exit 1
            ;;
    esac
}

SELFTEST_VALUE="0"
FACTORY_NAME_SUFFIX="nofactory"
if [[ "$FACTORY_MODE" == "factory" ]]; then
    SELFTEST_VALUE="1"
    FACTORY_NAME_SUFFIX="factory"
fi

TMP_CONFIG_DIR="$(mktemp -d)"
PACKAGING_CONFIG_FILE=""
TMP_SDKCONFIG_DEFAULTS="$TMP_CONFIG_DIR/sdkconfig.efuse_backfill.defaults"
EFUSE_BUILD_DIR="build/efuse-backfill"
EFUSE_SDKCONFIG_PATH="$EFUSE_BUILD_DIR/sdkconfig"
BUILD_DIR="build/default"
SDKCONFIG_PATH=""
PROFILE_NAME_SUFFIX=""
FIRMWARE_OUTPUT_DIR="firmware"
PROFILE_DIR_NAME="${BUILD_PROFILE:-default}"
FIRMWARE_BASE_DIR="$FIRMWARE_OUTPUT_DIR"
PACKAGE_OUTPUT_DIR=""

cleanup() {
    rm -rf "$TMP_CONFIG_DIR"
}

trap cleanup EXIT

if [[ "$MODE" == "efuse_backfill" ]]; then
    prepare_efuse_backfill_sdkconfig_defaults "$TMP_SDKCONFIG_DEFAULTS"
elif [[ "$MODE" == "dev" ]]; then
    :
elif [[ "$MODE" == "single" ]]; then
    SINGLE_TARGET="$(target_from_config_path "$CONFIG_FILE" || true)"
    configure_package_build_for_target "${SINGLE_TARGET:-}"
elif [[ "$MODE" != "batch" ]]; then
    configure_package_build_for_target ""
fi

PROFILE_DIR_NAME="${BUILD_PROFILE:-default}"
PACKAGE_OUTPUT_DIR="${FIRMWARE_BASE_DIR}/${PROFILE_DIR_NAME}/${FACTORY_NAME_SUFFIX}"

if [[ "$MODE" == "batch" ]]; then
    GIT_TAG="$(git describe --tags --always)"
    mkdir -p "${PACKAGE_OUTPUT_DIR}/ota"
    for target in "${TARGET_LIST[@]}"; do
        target="${target//[[:space:]]/}"
        if [[ -z "$target" ]]; then
            echo "ERROR: empty target found in target list"
            exit 6
        fi
        if [[ ! -f "config-${target}.cvs" && ! -f "config-${target}.csv" ]]; then
            echo "ERROR: config file not found for target '$target' (expected config-${target}.cvs or config-${target}.csv)"
            exit 7
        fi
    done
fi

if [[ "$MODE" != "efuse_backfill" && "$MODE" != "dev" && -z "$BUILD_PROFILE" ]] && build_uses_stale_efuse_defaults; then
    echo "[pre] Detected stale eFuse recovery CMake cache in build/default, running fullclean to restore normal build state..."
    run_fullclean_for_build_dir "build/default"
fi

if [[ "$MODE" == "dev" ]]; then
    run_dev_action "$DEV_ACTION" "$DEV_TARGET" "$DEV_PORT"
    exit 0
fi

if [[ "$MODE" == "single" ]]; then
    LT_UPGRADE_TARGET="$(target_from_config_path "$CONFIG_FILE" || true)"
    if [[ "$LT_UPGRADE" -eq 1 && -z "${LT_UPGRADE_TARGET:-}" ]]; then
        echo "ERROR: --lt-upgrade in single-file mode requires config-<target>.cvs or config-<target>.csv"
        exit 2
    fi
    PACKAGING_CONFIG_FILE="$TMP_CONFIG_DIR/$(basename "$CONFIG_FILE")"
    echo "[0/5] Preparing temporary config from $CONFIG_FILE with selftest=$SELFTEST_VALUE"
    set_selftest_value_in_config "$CONFIG_FILE" "$SELFTEST_VALUE" "$PACKAGING_CONFIG_FILE"
elif [[ "$MODE" == "batch" ]]; then
    echo "[0/5] Preparing temporary config files with selftest=$SELFTEST_VALUE"
    for target in "${TARGET_LIST[@]}"; do
        target="${target//[[:space:]]/}"
        config_path="config-${target}.cvs"
        if [[ ! -f "$config_path" ]]; then
            config_path="config-${target}.csv"
        fi
        packaging_config_path="$TMP_CONFIG_DIR/$(basename "$config_path")"
        set_selftest_value_in_config "$config_path" "$SELFTEST_VALUE" "$packaging_config_path"
    done
fi

if [[ "$DO_FULLCLEAN" -eq 1 ]]; then
    echo "[1/5] Fullclean requested; target build directories will be cleaned before build"
    if [[ "$MODE" == "efuse_backfill" ]]; then
        run_fullclean_for_build_dir "$EFUSE_BUILD_DIR" "$EFUSE_SDKCONFIG_PATH"
    fi
else
    echo "[1/5] Cleaning package-local artifacts..."
    rm -f config.bin
    if [[ "$MODE" == "single" || "$MODE" == "efuse_backfill" ]]; then
        rm -f "$OUTPUT_BIN"
    else
        for target in "${TARGET_LIST[@]}"; do
            target="${target//[[:space:]]/}"
            rm -f "${PACKAGE_OUTPUT_DIR}/${target}.${FACTORY_NAME_SUFFIX}${PROFILE_NAME_SUFFIX}.${GIT_TAG}.bin"
        done
    fi
fi

if [[ "$MODE" == "efuse_backfill" ]]; then
    rm -rf "$EFUSE_BUILD_DIR"
    if [[ "$DO_FULLCLEAN" -eq 1 ]]; then
        echo "[2/3] Building eFuse backfill recovery firmware after fullclean..."
        run_idf -B "$EFUSE_BUILD_DIR" -D SDKCONFIG="$EFUSE_SDKCONFIG_PATH" -D SDKCONFIG_DEFAULTS="$TMP_SDKCONFIG_DEFAULTS" build
    elif [[ "$DO_REBUILD" -eq 1 ]]; then
        echo "[2/3] Building eFuse backfill recovery firmware..."
        run_idf -B "$EFUSE_BUILD_DIR" -D SDKCONFIG="$EFUSE_SDKCONFIG_PATH" -D SDKCONFIG_DEFAULTS="$TMP_SDKCONFIG_DEFAULTS" build
    else
        echo "[2/3] Building eFuse backfill recovery firmware..."
        run_idf -B "$EFUSE_BUILD_DIR" -D SDKCONFIG="$EFUSE_SDKCONFIG_PATH" -D SDKCONFIG_DEFAULTS="$TMP_SDKCONFIG_DEFAULTS" build
    fi
else
    if [[ "$MODE" == "single" ]]; then
        build_current_firmware_artifacts "[2/5]"

        echo "[3/5] Generating config.bin from temporary config based on $CONFIG_FILE (size=$NVS_SIZE)..."
        "$IDF_PYTHON" "$NVS_GEN" generate "$PACKAGING_CONFIG_FILE" config.bin "$NVS_SIZE"

        echo "[4/5] Merging full image (with config) -> $OUTPUT_BIN"
        BUILD_DIR="$BUILD_DIR" ./merge_bin.sh -c "$OUTPUT_BIN"

        if [[ "$LT_UPGRADE" -eq 1 ]]; then
            ota_output_dir="${PACKAGE_OUTPUT_DIR}/ota"
            mkdir -p "$ota_output_dir"
            cp "${BUILD_DIR}/esp-miner.bin" "${ota_output_dir}/esp-miner.bin"
            cp "${BUILD_DIR}/www.bin" "${ota_output_dir}/www.bin"
            echo "[5/5] Generating LT upgrade package for ${LT_UPGRADE_TARGET}..."
            run_lt_upgrade_package "$LT_UPGRADE_TARGET" "${BUILD_PROFILE:-default}" "$FACTORY_MODE"
        else
            echo "[5/5] Done: $OUTPUT_BIN"
        fi
    else
        echo "[3/5] Packaging targets for tag $GIT_TAG"
        ota_output_dir="${PACKAGE_OUTPUT_DIR}/ota"

        for target in "${TARGET_LIST[@]}"; do
            target="${target//[[:space:]]/}"
            configure_package_build_for_target "$target"
            build_current_firmware_artifacts "[2/5] ${target}:"

            config_path="config-${target}.cvs"
            if [[ ! -f "$config_path" ]]; then
                config_path="config-${target}.csv"
            fi
            packaging_config_path="$TMP_CONFIG_DIR/$(basename "$config_path")"
            output_path="${PACKAGE_OUTPUT_DIR}/${target}.${FACTORY_NAME_SUFFIX}${PROFILE_NAME_SUFFIX}.${GIT_TAG}.bin"

            cp "${BUILD_DIR}/esp-miner.bin" "${ota_output_dir}/esp-miner.bin"
            cp "${BUILD_DIR}/www.bin" "${ota_output_dir}/www.bin"

            echo "      Generating config.bin from temporary config based on $config_path (size=$NVS_SIZE)..."
            "$IDF_PYTHON" "$NVS_GEN" generate "$packaging_config_path" config.bin "$NVS_SIZE"

            echo "      Merging full image (with config) -> $output_path"
            BUILD_DIR="$BUILD_DIR" ./merge_bin.sh -c "$output_path"

            if [[ "$LT_UPGRADE" -eq 1 ]]; then
                echo "      Generating LT upgrade package for ${target}..."
                run_lt_upgrade_package "$target" "${BUILD_PROFILE:-default}" "$FACTORY_MODE"
            fi
        done

        echo "[5/5] Done: ${TARGET_LIST[*]}"
    fi
fi

if [[ "$MODE" == "efuse_backfill" ]]; then
    echo "[3/3] Exporting eFuse backfill recovery app -> $OUTPUT_BIN"
    cp "$EFUSE_BUILD_DIR/esp-miner.bin" "$OUTPUT_BIN"
    echo "[3/3] Done: $OUTPUT_BIN"
fi
