#!/bin/sh
# Remove a build e o cache gerados pela instalacao.
# Mantem a ISO do usuario, o memory card e os save states em states/.
cd "$(dirname "$0")" || exit 1
printf "Remover build/, generated/ e caches de jogos/naruto? [s/N] "
read -r answer
case "$answer" in
    s|S|y|Y) ;;
    *) echo "cancelado"; exit 0 ;;
esac
rm -rf build generated build/tools
rm -rf games/naruto/patched games/naruto/overlays games/naruto/vu1 \
       games/naruto/disc games/naruto/PRG games/naruto/MODULES \
       games/naruto/shots
rm -f games/naruto/entries.txt games/naruto/patches.txt \
      games/naruto/explore.ps2 games/naruto/explore.log \
      games/naruto/explore_ram.bin games/naruto/explore_ram2.bin \
      games/naruto/early_dump.bin games/naruto/misses.txt \
      games/naruto/.analysis-key games/naruto/last_run.log
echo "removido. ISO, memory card, states e game_settings.ini foram preservados."
echo "Rode ./instalar.sh para gerar de novo."
