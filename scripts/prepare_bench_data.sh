#!/usr/bin/env bash
# Rebuilds the benchmark audio used in docs/BENCHMARKS.md from two public sources:
#   librosa example data   https://github.com/librosa/data   (commit d151e047)
#   ESC-50                 https://github.com/karolpiczak/ESC-50   (commit 33c8ce9e)
# Needs git and ffmpeg. Writes into $OUT (default ./bench_audio); installs nothing.
#
# Caveat: the librosa music files are high-bitrate Ogg Vorbis, i.e. already lossy. They are the
# best openly licensed music that was reachable from the build machine, but a codec test on
# lossless studio sources (e.g. MUSDB18-HQ) would be better.
#
# `dense_electronic.wav` from the original run is not rebuilt here: its source was not recorded,
# so its results in BENCHMARKS.md cannot be reproduced exactly.
set -euo pipefail
OUT="${OUT:-$PWD/bench_audio}"
SRC="${SRC:-$PWD/bench_sources}"
mkdir -p "$OUT" "$OUT/heldout" "$SRC"
[ -d "$SRC/librosa-data" ] || git clone https://github.com/librosa/data "$SRC/librosa-data"
[ -d "$SRC/esc50" ] || git clone --depth 1 https://github.com/karolpiczak/ESC-50 "$SRC/esc50"
L="$SRC/librosa-data/audio"
E="$SRC/esc50/audio"

cut() {  # cut IN OUT START DURATION
    ffmpeg -v error -y -ss "$3" -t "$4" -i "$1" -c:a pcm_s16le "$2"
}

cut "$L/admiralbob77_-_Choice_-_Drum-bass.hq.ogg" "$OUT/bass_heavy_drum_bass.wav" 0 30
cut "$L/456440__inspectorj__bird-whistling-robin-single-13.hq.ogg" "$OUT/high_freq_birdsong.wav" 0 30
cut "$L/Hungarian_Dance_number_5_-_Allegro_in_F_sharp_minor_(string_orchestra).hq.ogg" "$OUT/instrumental_strings.wav" 0 30
cut "$L/sorohanro_-_solo-trumpet-06.hq.ogg" "$OUT/instrumental_trumpet.wav" 0 30
cut "$L/5703-47212-0000.hq.ogg" "$OUT/speech_librispeech16k.wav" 0 30
cut "$L/Karissa_Hobbs_-_Let's_Go_Fishin'.hq.ogg" "$OUT/vocal_music.wav" 0 30

cp "$E/5-181766-A-10.wav" "$OUT/ambient_rain.wav"
cp "$E/5-200461-A-11.wav" "$OUT/ambient_sea_waves.wav"
cp "$E/5-204352-A-13.wav" "$OUT/high_freq_crickets.wav"
cp "$E/5-201194-A-38.wav" "$OUT/sfx_clock_tick.wav"
cp "$E/5-218980-A-30.wav" "$OUT/sfx_door_knock.wav"
cp "$E/5-160614-A-48.wav" "$OUT/sfx_fireworks.wav"
cp "$E/5-221528-A-39.wav" "$OUT/sfx_glass_breaking.wav"

# Music that was not used for psychoacoustic tuning (it is in ANCLE-LM's training data, which
# does not affect quality, only the LM/MIX file-size gain).
cut "$L/147793__setuniman__sweet-waltz-0i-22mi.hq.ogg" "$OUT/heldout/heldout_waltz.wav" 20 30
cut "$L/442789__lena-orsa__happy-music-pistachio-ice-cream-ragtime.hq.ogg" "$OUT/heldout/heldout_ragtime.wav" 20 30
cut "$L/Kevin_MacLeod_-_P_I_Tchaikovsky_Dance_of_the_Sugar_Plum_Fairy.hq.ogg" "$OUT/heldout/heldout_tchaikovsky.wav" 20 30
echo "benchmark audio in $OUT"
