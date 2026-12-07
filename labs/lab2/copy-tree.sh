#!/bin/bash

# Copy the directory structure of SOURCE to TARGET without copying files.

usage() {
    printf 'Usage: %s [-hvn] [--] SOURCE TARGET\n' "${0##*/}"
    printf '%s\n' \
        '    -h        Display a brief usage summary' \
        '    -v        Display created directories' \
        '    -n        Display planned paths without creating directories' \
        '    --help    Display details and examples'
}

long_help() {
    usage
    printf '\n'
    printf '%s\n' \
        'Copy the directory structure of SOURCE to TARGET without copying files.' \
        'SOURCE must be an existing directory. TARGET is created if necessary.' \
        'Relative paths are resolved from the current working directory.' \
        'Options may appear before, between, or after the paths. Short options may be combined.' \
        'Use -- to end option parsing before a path beginning with a dash.' \
        'The dry-run option (-n) takes precedence over verbose output (-v).'
    printf '\nExamples:\n  %s -v ./source ./target\n  %s ./source ./target -n\n  %s -- -source -target\n' \
        "${0##*/}" "${0##*/}" "${0##*/}"
}

die() {
    printf 'Error: %s\n' "$1" >&2
    exit 1
}

create_directory() {
    local destination=$1 directory index status=0
    local -a missing=()

    if "$verbose"; then
        # Include any parent directories created by mkdir -p.
        directory=$destination
        while [[ ! -d "$directory" ]]; do
            missing+=("$directory")
            directory=${directory%/*}
            directory=${directory:-/}
        done
    fi

    mkdir -p -- "$destination" 2>/dev/null || status=$?
    for ((index = ${#missing[@]} - 1; index >= 0; --index)); do
        directory=${missing[index]}
        if [[ -d "$directory" ]]; then
            printf 'Created directory: %s\n' "$directory" || die "Cannot write output"
        fi
    done
    (( status == 0 )) || die "Cannot create directory: $destination"
}

verbose=false
dry_run=false
paths=()

while (( $# > 0 )); do
    case "$1" in
        --help) long_help; exit 0 ;;
        --)
            shift
            paths+=("$@")
            break
            ;;
        --*) die "Unknown option: $1" ;;
        -?*)
            OPTIND=1  # getopts получает новый список из одного аргумента.
            while getopts ':hvn' opt "$1"; do
                case "$opt" in
                    h) usage; exit 0 ;;
                    v) verbose=true ;;
                    n) dry_run=true ;;
                    \?) die "Unknown option: -$OPTARG" ;;
                esac
            done
            ;;
        *) paths+=("$1") ;;
    esac
    shift
done

# Восстанавливаем позиционные аргументы в исходном порядке.
set -- "${paths[@]}"

#   ↓ - число аргументов
[[ $# -eq 2 ]] || die "Expected exactly two directory paths"

#   ↓ - directory 
[[ -d "$1" ]] || die "Invalid source directory: $1"

#   ↓ - non-empty
[[ -n "$2" ]] || die "Empty target path"

# проверяем завимимости
for dependency in realpath find mkdir mktemp rm; do
    command -v "$dependency" >/dev/null 2>&1 || die "Required command not found: $dependency"
done

# realpath -e требует существующий путь, -z завершает вывод нулевым байтом.
# read -d '' читает до этого байта, а IFS= сохраняет пробелы по краям.
IFS= read -r -d '' source < <(realpath -ez -- "$1" 2>/dev/null) \
    || die "Invalid source path: $1"

# realpath -m разрешает отсутствующие части пути.
IFS= read -r -d '' target < <(realpath -mz -- "$2" 2>/dev/null) \
    || die "Invalid target path: $2"

# Если цель уже существует, она должна быть каталогом.
if [[ -e "$target" && ! -d "$target" ]]; then
    die "Target is not a directory: $target"
fi

snapshot=$(mktemp 2>/dev/null) || die "Cannot create snapshot"
# при завершении удаляем временный файл
trap 'rm -f -- "$snapshot" 2>/dev/null || die "Cannot remove snapshot: $snapshot"' EXIT

# завершаем обход до начала создания целевых каталогов
find "$source" -type d -printf '%P\0' 2>/dev/null > "$snapshot" \
    || die "Cannot read source directory: $source"

while IFS= read -r -d '' path; do
    destination=$target
    if [[ -n "$path" ]]; then
        destination="${target%/}/$path"
    fi

    if "$dry_run"; then
        printf '%s\n' "$destination" || die "Cannot write output"
    else
        create_directory "$destination"
    fi
done < "$snapshot" || die "Cannot process snapshot"
