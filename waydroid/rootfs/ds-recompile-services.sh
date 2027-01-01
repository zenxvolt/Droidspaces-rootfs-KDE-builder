#!/system/bin/sh
# Recompiles services.jar and every jar that was compiled against it, after
# services.jar was changed. Without this Android rejects the precompiled code
# and runs its system server slowly.
#
# Runs with the rootfs as / (chroot, or a shell in the running container), as
# root. /apex must be there. Everything else is read from the existing files.
set -e
art=/apex/com.android.art/bin/dex2oat64
dir=/system/framework/oat/arm64
tmp=${1:-/data/local/tmp}/ds-oat
export ANDROID_ROOT=/system ANDROID_DATA=/data ANDROID_ART_ROOT=/apex/com.android.art
export ANDROID_I18N_ROOT=/apex/com.android.i18n ANDROID_TZDATA_ROOT=/apex/com.android.tzdata

# A "key<NUL>value<NUL>" entry from the header of a compiled file.
entry() { head -c 65536 "$1" | tr '\0' '\n' | grep -a -A1 "^$2\$" | tail -n 1; }

BOOTCLASSPATH=$(entry $dir/services.odex bootclasspath)
[ -n "$BOOTCLASSPATH" ] || { echo "no bootclasspath in services.odex" >&2; exit 1; }
export BOOTCLASSPATH DEX2OATBOOTCLASSPATH="$BOOTCLASSPATH"

compile() { # compiled file, jar
    context=$(entry "$1" classpath | sed 's/![^*:]*\*[0-9]*//g; s/\*[0-9]*//g' |
        awk '{ # a jar with several dex files is listed once per file
            out = ""; n = split($0, part, ":")
            for (i = 1; i <= n; i++) if (i == 1 || part[i] != last) { out = out (i > 1 ? ":" : "") part[i]; last = part[i]; sub(/^.*\[/, "", last) }
            print out }')
    rm -rf "$tmp"; mkdir -p "$tmp"
    image=
    [ -e "${1%.odex}.art" ] && image="--app-image-file=$tmp/new.art"
    $art --dex-file="$2" --dex-location="$2" --oat-file="$tmp/new.odex" --output-vdex="$tmp/new.vdex" \
        $image --instruction-set=arm64 --instruction-set-variant=generic --compiler-filter=speed \
        --class-loader-context="$context" --compilation-reason=prebuilt \
        --runtime-arg -Xms64m --runtime-arg -Xmx512m
    for ext in odex vdex art; do
        [ -e "$tmp/new.$ext" ] || continue
        chmod 0644 "$tmp/new.$ext"
        cp "$tmp/new.$ext" "${1%.odex}.$ext.new"
        mv "${1%.odex}.$ext.new" "${1%.odex}.$ext"
    done
    rm -rf "$tmp"
    echo "recompiled $2"
}

list=
for file in $dir/*.odex; do
    [ "$file" = $dir/services.odex ] && continue
    case "$(entry "$file" classpath)" in *"/system/framework/services.jar"*) list="$list $file" ;; esac
done
compile $dir/services.odex /system/framework/services.jar
for file in $list; do
    name=${file##*/}; name=${name%.odex}
    case "$name" in
        *@classes) jar="/$(echo "${name%@classes}" | tr '@' '/')" ;;
        *)         jar="/system/framework/$name.jar" ;;
    esac
    compile "$file" "$jar"
done
