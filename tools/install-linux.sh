#!/bin/sh
# Install the extracted Distill Linux package for the current user.

set -eu

usage()
{
    cat <<'EOF'
Usage: ./Distill/install.sh [--prefix DIR] [--uninstall]

Install Distill under DIR (default: $HOME/.local), adding command-line
launchers in DIR/bin and a desktop entry with its icon for the application
menu. Use --uninstall to remove the installed files.
EOF
}

prefix="${HOME}/.local"
uninstall=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --prefix)
            if [ "$#" -lt 2 ]; then
                echo "install.sh: --prefix needs a directory" >&2
                exit 2
            fi
            prefix=$2
            shift 2
            ;;
        --prefix=*)
            prefix=${1#*=}
            shift
            ;;
        --uninstall)
            uninstall=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "install.sh: unknown option: $1" >&2
            exit 2
            ;;
    esac
done

case "$prefix" in
    /*) ;;
    *) prefix="$PWD/$prefix" ;;
esac

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
bin_dir="$prefix/bin"
app_dir="$prefix/lib/distill"
data_dir="$prefix/share"
desktop_dir="$data_dir/applications"
icon_dir="$data_dir/icons/hicolor"
desktop_file="$desktop_dir/org.distill.Reader.desktop"

refresh_caches()
{
    if command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database "$desktop_dir" >/dev/null 2>&1 || true
    fi
    if command -v gtk-update-icon-cache >/dev/null 2>&1; then
        gtk-update-icon-cache -q -t -f "$icon_dir" >/dev/null 2>&1 || true
    fi
}

if [ "$uninstall" -eq 1 ]; then
    for name in distill distill-tui distill-fb distill-fb-x11 distill-gtk distill-arm-b; do
        link="$bin_dir/$name"
        if [ -L "$link" ]; then
            target=$(readlink "$link" 2>/dev/null || true)
            case "$target" in
                "$app_dir"/*) rm -f "$link" ;;
            esac
        fi
    done
    rm -rf "$app_dir"
    rm -f "$desktop_file"
    rm -f "$icon_dir/scalable/apps/org.distill.Reader.svg"
    rm -f "$icon_dir/48x48/apps/org.distill.Reader.png"
    refresh_caches
    echo "Removed Distill from $prefix"
    exit 0
fi

for required in \
    bin/distill-gtk \
    share/applications/org.distill.Reader.desktop \
    share/icons/hicolor/scalable/apps/org.distill.Reader.svg \
    share/icons/hicolor/48x48/apps/org.distill.Reader.png
do
    if [ ! -f "$source_dir/$required" ]; then
        echo "install.sh: missing $source_dir/$required; run this script from the extracted Distill package" >&2
        exit 1
    fi
done

mkdir -p "$bin_dir" "$prefix/lib" "$desktop_dir" \
    "$icon_dir/scalable/apps" "$icon_dir/48x48/apps"
rm -rf "$app_dir"
mkdir -p "$app_dir"
for item in bin lib share licenses; do
    if [ -e "$source_dir/$item" ]; then
        cp -R "$source_dir/$item" "$app_dir/"
    fi
done

for file in "$app_dir"/bin/*; do
    [ -f "$file" ] || continue
    name=${file##*/}
    ln -sf "$file" "$bin_dir/$name"
done

while IFS= read -r line || [ -n "$line" ]; do
    case "$line" in
        Exec=*) printf 'Exec=%s\n' "$bin_dir/distill-gtk" ;;
        TryExec=*) printf 'TryExec=%s\n' "$bin_dir/distill-gtk" ;;
        *) printf '%s\n' "$line" ;;
    esac
done < "$source_dir/share/applications/org.distill.Reader.desktop" > "$desktop_file"

cp "$source_dir/share/icons/hicolor/scalable/apps/org.distill.Reader.svg" \
   "$icon_dir/scalable/apps/org.distill.Reader.svg"
cp "$source_dir/share/icons/hicolor/48x48/apps/org.distill.Reader.png" \
   "$icon_dir/48x48/apps/org.distill.Reader.png"

refresh_caches

echo "Installed Distill under $prefix"
case ":${PATH:-}:" in
    *":$bin_dir:"*) ;;
    *) echo "Add $bin_dir to PATH to run Distill commands from a terminal." ;;
esac
echo "Distill is available in the application menu as Distill."
