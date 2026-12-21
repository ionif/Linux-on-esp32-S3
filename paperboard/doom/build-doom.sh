#!/usr/bin/env bash
# build-doom.sh SRC OUT - cross-compile doomgeneric (checkout SRC at DOOMGENERIC_REV below) with the
# PaperS3 platform into the stripped FDPIC binary OUT.
# 320x200 palette indices (CMAP256); no sound; zone size from -kb (doomgeneric-papers3.patch).
set -euo pipefail
# Pinned doomgeneric commit (read by build/container-build.sh, which clones it).
DOOMGENERIC_REV=e257a09527062bfb986b6e5e0780839b6cbd5b71
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
src=$1 out=$2
source "$here/../../experiments/mmu-poc/programs/env.sh"
d=$src/doomgeneric
# Start from the pinned commit every time: the checkout persists between builds, and an older
# version of the patch may already be applied.
git -C "$src" checkout -q -- . && git -C "$src" clean -fdq
patch -d "$src" -p1 --forward --batch < "$here/doomgeneric-papers3.patch"
# No slow start when turning: vanilla turns at a third of the speed for the first 6 tics a turn key
# is held, which at ~6 shown frames/s reads as input lag.
sed -i 's/^#define SLOWTURNTICS.*/#define SLOWTURNTICS 0/' "$d/g_game.c"
grep -q '^#define SLOWTURNTICS 0' "$d/g_game.c"
objs="dummy am_map doomdef doomstat dstrings d_event d_items d_iwad d_loop d_main d_mode d_net f_finale f_wipe
 g_game hu_lib hu_stuff info i_cdmus i_endoom i_joystick i_scale i_sound i_system i_timer memio m_argv m_bbox
 m_cheat m_config m_controls m_fixed m_menu m_misc m_random p_ceilng p_doors p_enemy p_floor p_inter p_lights
 p_map p_maputl p_mobj p_plats p_pspr p_saveg p_setup p_sight p_spec p_switch p_telept p_tick p_user r_bsp
 r_data r_draw r_main r_plane r_segs r_sky r_things sha1 sounds statdump st_lib st_stuff s_sound tables v_video
 wi_stuff w_checksum w_file w_main w_wad z_zone w_file_stdc i_input i_video doomgeneric"
# PB_ZONE_SMALL, PB_ZONE_FIRST, PB_SMALL_FB: few and late 64 KB blocks, so that Doom starts after other
# games have broken up the memory.
small="-DPB_ZONE_SMALL -DPB_ZONE_FIRST=252 -DPB_SMALL_FB"
flags="$CFLAGS $small -DNORMALUNIX -DLINUX -D_DEFAULT_SOURCE -DCMAP256 -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 -w"
obj=$(mktemp -d)
trap 'rm -rf "$obj"' EXIT
export CC flags d obj
# -O2 (speed) instead of the size-first -Os for the hot code: the frame conversion and Doom's 3D
# renderer.
# -Os turns divisions by constants into divide instructions.
fast="r_draw r_plane r_segs r_bsp r_main r_things m_fixed"
export fast
printf '%s\n' $objs | xargs -P "${JOBS:-8}" -I{} sh -c 'o=; case " $fast " in *" {} "*) o=-O2;; esac; "$CC" $flags $o -c "$d/{}.c" -o "$obj/{}.o"'
"$CC" $flags -O2 -Wall -Wextra -I"$d" -DPB_OK_YES_VAR=messageToPrint -DPB_DOOM_STATE -c "$here/doomgeneric_papers3.c" -o "$obj/doomgeneric_papers3.o"
# Doom recurses through the BSP while rendering: a bigger stack than the 64 KiB default.
"$CC" $CFLAGS -Wl,--gc-sections,-z,stack-size=131072 "$obj"/*.o -o "$out" -lm
"${CC%gcc}strip" "$out"
"${CC%gcc}size" "$out"
