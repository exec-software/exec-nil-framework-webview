#!/bin/sh
set -eu

opener=$1
fixture=$(mktemp -d)
trap 'rm -rf "$fixture"' EXIT
export XDG_CONFIG_HOME="$fixture/config" XDG_DATA_HOME="$fixture/data"
export XDG_CONFIG_DIRS="$fixture/no-config" XDG_DATA_DIRS="$fixture/no-data"
export GIO_USE_VFS=local GIO_USE_PORTALS=0
export DBUS_SESSION_BUS_ADDRESS="unix:path=$fixture/no-bus"
export NILWV_OPEN_TEST_RECEIPT="$fixture/opened"
mkdir -p "$XDG_CONFIG_HOME" "$XDG_DATA_HOME/applications" "$fixture/project space"

cat > "$fixture/editor" <<'EOF'
#!/bin/sh
printf '%s\n' "$1" >> "$NILWV_OPEN_TEST_RECEIPT"
EOF
chmod 700 "$fixture/editor"
cat > "$XDG_DATA_HOME/applications/nilwv-test.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=NIL fixture editor
Exec="$fixture/editor" %f
MimeType=text/plain;
EOF
cat > "$XDG_CONFIG_HOME/mimeapps.list" <<'EOF'
[Default Applications]
text/plain=nilwv-test.desktop;
EOF

cd "$fixture/project space"
root=$PWD
doc='instructions 🧪.md'
printf '%s\n' '# Verified instructions' > "$doc"
digest=$(sha256sum "$doc")
digest=${digest%% *}

refuse() {
    if "$opener" "$@"; then
        printf '%s\n' 'Unexpectedly opened an unverified document' >&2
        exit 1
    fi
}

refuse "$root" "$doc" application/x-desktop "$digest"
refuse "$root" "../$doc" text/plain "$digest"
refuse "$root" "$doc" text/plain 1111111111111111111111111111111111111111111111111111111111111111
ln -s "$doc" relative-link.md
refuse "$root" relative-link.md text/plain "$digest"
chmod 700 "$doc"
refuse "$root" "$doc" text/plain "$digest"
chmod 600 "$doc"
printf 'bad\000text' > binary.md
binary_digest=$(sha256sum binary.md)
refuse "$root" binary.md text/plain "${binary_digest%% *}"
test ! -e "$NILWV_OPEN_TEST_RECEIPT"

"$opener" "$root" "$doc" text/markdown "$digest"
for attempt in 1 2 3 4 5 6 7 8 9 10; do
    if [ -s "$NILWV_OPEN_TEST_RECEIPT" ]; then break; fi
    sleep 0.05
done
test "$(cat "$NILWV_OPEN_TEST_RECEIPT")" = "$root/$doc"

mv -- "$root" "$fixture/moved"
mkdir -- "$root"
cp -- "$doc" "$root/$doc"
refuse "$root" "$doc" text/plain "$digest"
test "$(wc -l < "$NILWV_OPEN_TEST_RECEIPT")" -eq 1
