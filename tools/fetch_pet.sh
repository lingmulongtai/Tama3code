#!/bin/sh
# Download a pet's spritesheet from codex-pets.net by slug (default: maomao-kusuriya).
# Pets are third-party artwork: keep them out of the repo (assets/pet-src/ is gitignored).
set -eu
slug="${1:-maomao-kusuriya}"
dir="$(dirname "$0")/../assets/pet-src"
mkdir -p "$dir"
curl -fsS "https://codex-pets.net/api/pets/$slug" -o "$dir/pet.json"
url=$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['pet']['spritesheetUrl'])" "$dir/pet.json")
curl -fsS "$url" -o "$dir/spritesheet.webp"
echo "saved $dir/spritesheet.webp"
