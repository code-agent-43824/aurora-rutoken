#!/usr/bin/env bash
# Проверяем порядок публикации на локальной истории и готовых пакетах, без GitHub.
set -euo pipefail

publish="$PWD/ci/publish-release.sh"
rpms=$(realpath "${1:?directory with the verified RPMs is required}")
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cp -r rpm "$work/"
cd "$work"
git init -q -b main
git remote add origin .
git config user.name "Publication test"
git config user.email "test@example.invalid"
git add rpm
git commit -qm "Initial RPM sources"
export PUBLISH_DRY_RUN=1
GITHUB_SHA=$(git rev-parse HEAD)
export GITHUB_SHA

check_result() {
    bash "$publish" "$rpms" >result
    grep -F "$1" result
}

check_result "Dry run: local four-RPM set is valid"
mkdir docs
echo "Documentation only" >docs/STATUS.md
git add docs
git commit -qm "Update documentation"
check_result "Dry run: local four-RPM set is valid"

echo "Changed source" >main.cpp
git add main.cpp
git commit -qm "Update source"
check_result "Skipping obsolete build $GITHUB_SHA"
GITHUB_SHA=$(git rev-parse HEAD)
check_result "Dry run: local four-RPM set is valid"
