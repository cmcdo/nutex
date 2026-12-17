#!/bin/sh
# Package a curl driver in place of Helios; exercise the real launcher and compiler.
set -eu
work=$(mktemp -d "${TMPDIR:-/tmp}/nutex-desktop.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
export XDG_CONFIG_HOME="$work/config"
export CHECK_LIVE="$PWD/check_live.py"
export PROJECT="$work/project"
mkdir "$PROJECT" "$PROJECT/chapters"
cat > "$PROJECT/main.tex" <<'TEX'
\documentclass{article}
\begin{document}
\input{chapters/intro}
\end{document}
TEX
echo Original > "$PROJECT/chapters/intro.tex"
ln -s ../main.tex "$PROJECT/chapters/link.tex"
cat > "$work/browser" <<'DRIVER'
#!/bin/sh
set -eu
cd "$PROJECT"
url=$2
post() { curl --noproxy '*' -fsS --data-binary "$2" "$url$1"; }
reject() {
    code=$(curl --noproxy '*' -sS -o /dev/null -w '%{http_code}' --data-binary "$2" "$url$1")
    test "$code" = 400
}
curl --noproxy '*' -fsS "$url" | grep 'class FontCache' > /dev/null
post settings '2 1 61' | grep -qx '2 1 61'
post settings '' | grep -qx '2 1 61'
reject settings '4 0 91'
post settings '3 1 64 2 18 0 1 0' | grep -qx '3 1 64 2 18 0 1 0'
reject settings '3 1 64 9 18 0 1 0'
reject settings '3 1 64 2 99 0 1 0'
post settings '' | grep -qx '3 1 64 2 18 0 1 0'
reject dir ..
post dir chapters | grep -q 'fintro.tex'
reject open link.tex
reject open ../main.tex
post open intro.tex | grep -q Original
post build '' | grep -q '^Built in '
post live 'Text \undefinedXYZ.' | grep -q 'Draft: undefined command'
post draft off
post build '' | grep -q '^Built in '
cp main.pdf before.pdf
post caret '1 3' | grep -Eq '^1 [0-9]+ [0-9]+ [1-9][0-9]* 0$'
test "$(post caret '1 8' | cut -d' ' -f2)" -gt "$(post caret '1 7' | cut -d' ' -f2)"
reject reverse '0 0 0'
post reverse '1 15000 13200' | grep -qx 'chapters/intro.tex'
cmp before.pdf main.pdf
post live '\[
\int_0^1
\]' | grep -q '^Built in '
post caret '2 4' | grep -Eq '^1 [0-9]+ [0-9]+ 0 [1-9][0-9]*$'
post 'live?first=1&last=1' 'Unsaved edit.' > stream
grep -aq NUGP stream
curl --noproxy '*' -fsS "${url}font/2/1" > font
grep -aq '^NUGF' font
python3 "$CHECK_LIVE" "$url"
cp main.pdf good.pdf
reject live '\undefinedXYZ'
cmp good.pdf main.pdf
post build '' | grep -q '^Built in '
grep -qx Original chapters/intro.tex
post new notes.tex > /dev/null
post save 'Saved text.' > /dev/null
grep -qx 'Saved text.' chapters/notes.tex
echo External > chapters/notes.tex
reject save Overwrite
grep -qx External chapters/notes.tex
DRIVER
chmod +x "$work/browser"
touch "$work/nb-renderer" "$work/nb-gpu" "$work/nb-network"
make OUT="$work/out" HELIOS="$work" NUTEX="$1"
"$work/out/nutex-editor" "$PROJECT/main.tex"
