#!/bin/bash

# проверка обязательных команд
# независимость арг. от местоположения
# --help длинная справка
# скрыть ошибки от внешних команд

# EOF_USAGE - метка начала и конца блока
# ${0##*/} - имя файла скрипта

usage() {
    cat << EOF_USAGE
Usage: ${0##*/} [-hvn] SOURCE TARGET

Copy directory structure without copying files.

Options:
    -h    Display this help
    -v    Display created directories
    -n    Display planned paths without creating directories
EOF_USAGE
}

die() {
    printf 'Error: %s\n' "$1" >&2
    exit 1
}

verbose=false
dry_run=false

#              ↓ - вкл. ручную обработку ошибок (1)
while getopts ':hvn' opt; do
    case "$opt" in
        h) usage; exit 0 ;;
        v) verbose=true ;;
        n) dry_run=true ;;
        \?) die "Unknown option: -$OPTARG" ;; # <- за счёт этого (1) можем вывести своё сообщение
    esac
done

shift "$((OPTIND - 1))" # убираем из списка агруметтов всё, что обработано до этого

#   ↓ - число аргументов 
[[ $# -eq 2 ]] || die "Expected exactly two directory paths"

#   ↓ - directory 
[[ -d "$1" ]] || die "Invalid source directory: $1"

#   ↓ - non-emply
[[ -n "$2" ]] || die "Empty target path"

#                                       ↓ - требуем существование пути (z) вывод завершется \0 
# d - парный флаг, читает до \0
IFS= read -r -d '' source < <(realpath -ez -- "$1") \
    || die "Invalid source path: $1"
#↑ - отключаем разбиение на поля через пробел 

#                                       ↓ - разрешем отсутствие части пути 
IFS= read -r -d '' target < <(realpath -mz -- "$2") \
    || die "Invalid target path: $2"

 # если нe каталог, ошибка
if [[ -e "$target" && ! -d "$target" ]]; then
    die "Target is not a directory: $target"
fi

mkdir_opts=(-p)
if "$verbose"; then
    mkdir_opts+=(-v)
fi

# создаём временный со снапшотом
snapshot=$(mktemp) || die "Cannot create snapshot"
# при завершении удаляем
trap 'rm -f -- "$snapshot"' EXIT

# пишем в этот файл обход в глубину через find
find "$source" -type d -printf '%P\0' > "$snapshot" \
    || die "Cannot read source directory: $source"

while IFS= read -r -d '' path; do
    destination=$target
    if [[ -n "$path" ]]; then
        destination="${target%/}/$path"
    fi

    if "$dry_run"; then
        printf '%s\n' "$destination" || die "Cannot write output"
    else
        mkdir "${mkdir_opts[@]}" -- "$destination" \
            || die "Cannot create directory: $destination"
    fi
done < "$snapshot" || die "Cannot process snapshot"
