#!/usr/bin/env bash
# Единый порядок выпуска: гейт -> коммит -> тег -> СБОРКА ИЗ ЧИСТОГО ДЕРЕВА -> архив -> релиз.
# Использование: scripts/release.sh v0.5.9
set -euo pipefail
cd "$(dirname "$0")/.."
V="${1:?usage: scripts/release.sh vX.Y.Z}"
export TC_ONEDRIVE_TOOLCHAIN="${TC_ONEDRIVE_TOOLCHAIN:-/srv/work/tc_onedrive/toolchain/root}"

[ -z "$(git status --porcelain)" ] || { echo "ОШИБКА: рабочее дерево не чистое — сначала закоммитьте"; exit 1; }
[ -n "$(git tag -l "$V")" ] || { echo "ОШИБКА: тег $V не существует (создайте: git tag $V && git push origin $V)"; exit 1; }
[ "$(git describe --tags --exact-match)" = "$V" ] || { echo "ОШИБКА: HEAD не совпадает с тегом $V"; exit 1; }

tests/run_all.sh
./build.sh > build/build.log 2>&1
grep -qE "warning|error" build/build.log && { echo "ОШИБКА: предупреждения сборки"; exit 1; }
python3 - "$V" <<'PY'
import sys, zipfile
v=sys.argv[1]
for f in ('build/onedrive.wfx64','build/onedrive.wfx'):
    d=open(f,'rb').read()
    assert v.encode('utf-16-le') in d, f"{f}: версия {v} не вшита"
    assert b'dirty' not in d, f"{f}: в бинарнике 'dirty'"
z=zipfile.ZipFile('onedrive_wfx.zip','w',zipfile.ZIP_DEFLATED)
for f in ('build/onedrive.wfx','build/onedrive.wfx64','README.md','LICENSE','config.ini.example'):
    z.write(f, f.split('/')[-1])
z.close()
print("version check OK:", v)
PY
gh release create "$V" onedrive_wfx.zip --prerelease --title "$V" --notes "Pre-release build $V (stable requires owner approval)." 2>/dev/null || gh release upload "$V" onedrive_wfx.zip --clobber
echo "released $V"
