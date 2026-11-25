#!/bin/sh
# Download pets' spritesheets from codex-pets.net by slug into assets/pet-src/<slug>/.
# Pets are third-party artwork: keep them out of the repo (assets/pet-src/ is gitignored).
set -eu
[ $# -gt 0 ] || set -- maomao-kusuriya
for slug in "$@"; do
  dir="$(dirname "$0")/../assets/pet-src/$slug"
  mkdir -p "$dir"
  curl -fsS "https://codex-pets.net/api/pets/$slug" -o "$dir/pet.json"
  url=$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['pet']['spritesheetUrl'])" "$dir/pet.json")
  curl -fsS "$url" -o "$dir/spritesheet.webp"
  echo "saved $dir/spritesheet.webp"
done
