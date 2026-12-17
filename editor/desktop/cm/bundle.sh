#!/bin/sh
# The build directory contains an isolated, lockfile-pinned installation.
set -eu
out=$1
mkdir -p "$out"
cp cm/editor.js cm/package*.json "$out/"
cd "$out"
if ! cmp -s package-lock.json installed.lock || ! test -x node_modules/.bin/esbuild; then
    npm ci --ignore-scripts --no-audit --no-fund
    cp package-lock.json installed.lock
fi
node_modules/.bin/esbuild editor.js --bundle --format=iife --global-name=vimModule --target=es2020 --minify --outfile=editor.min.js
# Keep the library licences with the single executable.
{
    echo '/*!'
    for license in node_modules/@*/*/LICENSE node_modules/*/LICENSE; do
        echo "$license"
        cat "$license"
        echo
    done
    echo '*/'
    cat editor.min.js
} | sed 's@</script@<\\/script@g' > bundle.js
