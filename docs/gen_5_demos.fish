#!/usr/bin/env fish

set -l out_dir "$HOME/desk32/originals"
mkdir -p "$out_dir"

function generate_track
    set -l out_file $argv[1]
    set -l bpm $argv[2]
    set -l sr $argv[3]
    set -l duration $argv[4]
    set -l title $argv[5]

    # Bass frequencies (4 bars)
    set -l bf0 $argv[6]
    set -l bf1 $argv[7]
    set -l bf2 $argv[8]
    set -l bf3 $argv[9]

    # Pad chord voice 1..4 for each of the 4 bars
    set -l c0v1 $argv[10]; set -l c0v2 $argv[11]; set -l c0v3 $argv[12]; set -l c0v4 $argv[13]
    set -l c1v1 $argv[14]; set -l c1v2 $argv[15]; set -l c1v3 $argv[16]; set -l c1v4 $argv[17]
    set -l c2v1 $argv[18]; set -l c2v2 $argv[19]; set -l c2v3 $argv[20]; set -l c2v4 $argv[21]
    set -l c3v1 $argv[22]; set -l c3v2 $argv[23]; set -l c3v3 $argv[24]; set -l c3v4 $argv[25]

    set -l beat (math -s6 "60 / $bpm")
    set -l two_beats (math -s6 "120 / $bpm")
    set -l bar (math -s6 "240 / $bpm")
    set -l b2 (math -s6 "2 * $bar")
    set -l b3 (math -s6 "3 * $bar")
    set -l cycle (math -s6 "960 / $bpm")
    set -l sync_off (math -s6 "150 / $bpm")
    set -l eighth (math -s6 "30 / $bpm")
    set -l delay1 (math "round(15000 / $bpm)")
    set -l delay2 (math "round(30000 / $bpm)")
    set -l pad_lfo (math -s6 "$bpm / 240")
    set -l fade_out (math -s6 "$duration - 0.5")

    # --- 4小節サイクルの小節マスク ---
    set -l m0 "lt(mod(t,$cycle),$bar)"
    set -l m1 "gte(mod(t,$cycle),$bar)*lt(mod(t,$cycle),$b2)"
    set -l m2 "gte(mod(t,$cycle),$b2)*lt(mod(t,$cycle),$b3)"
    set -l m3 "gte(mod(t,$cycle),$b3)"

    # --- ドラム ---
    set -l kick "0.62*exp(-11*mod(t,$two_beats))*sin(2*PI*(48*mod(t,$two_beats)+3.1875*(1-exp(-32*mod(t,$two_beats)))))+0.38*gte(t,$sync_off)*exp(-13*mod(t-$sync_off,$bar))*sin(2*PI*(50*mod(t-$sync_off,$bar)+3.0*(1-exp(-34*mod(t-$sync_off,$bar)))))"
    set -l sn_body "0.28*gte(t,$beat)*exp(-22*mod(t-$beat,$two_beats))*sin(2*PI*(165*mod(t-$beat,$two_beats)+1.5*(1-exp(-40*mod(t-$beat,$two_beats)))))"
    set -l sn_env "0.34*gte(t,$beat)*exp(-16*mod(t-$beat,$two_beats))"
    set -l hh_env "(0.12+0.10*gte(mod(t,$beat),$eighth))*exp(-(72-24*gte(mod(t,$beat),$eighth))*mod(t,$eighth))"

    # --- シンセベース（2分音符） ---
    set -l bf "($bf0*$m0+$bf1*$m1+$bf2*$m2+$bf3*$m3)"
    set -l bu "mod(t,$two_beats)"
    set -l benv "0.36*min(1,mod(t,$two_beats)/0.015)*exp(-2.0*mod(t,$two_beats))*min(1,($two_beats-mod(t,$two_beats))/0.04)"
    set -l bass "$benv*sin(2*PI*$bf*$bu+0.45*sin(2*PI*$bf*$bu))"

    # --- ステレオコードパッド ---
    set -l f1 "($c0v1*$m0+$c1v1*$m1+$c2v1*$m2+$c3v1*$m3)"
    set -l f2 "($c0v2*$m0+$c1v2*$m1+$c2v2*$m2+$c3v2*$m3)"
    set -l f3 "($c0v3*$m0+$c1v3*$m1+$c2v3*$m2+$c3v3*$m3)"
    set -l f4 "($c0v4*$m0+$c1v4*$m1+$c2v4*$m2+$c3v4*$m3)"
    set -l pu "mod(t,$bar)"
    set -l penv "0.11*min(1,mod(t,$bar)/0.25)*min(1,($bar-mod(t,$bar))/0.35)*(0.88+0.12*sin(2*PI*$pad_lfo*t))"
    set -l pad_l "$penv*(sin(2*PI*$f1*$pu)+sin(2*PI*$f2*$pu)+sin(2*PI*$f3*$pu)+sin(2*PI*$f4*$pu))"
    set -l pad_r "$penv*(sin(2*PI*1.0025*$f1*$pu)+sin(2*PI*0.9975*$f2*$pu)+sin(2*PI*1.002*$f3*$pu)+sin(2*PI*0.998*$f4*$pu))"

    echo "生成中: $out_file (BPM=$bpm, SR=$sr, duration="$duration"s)"
    ffmpeg -y -hide_banner -loglevel error \
        -f lavfi -i "aevalsrc='$kick':s=$sr:d=$duration" \
        -f lavfi -i "aevalsrc='$sn_body':s=$sr:d=$duration" \
        -f lavfi -i "anoisesrc=color=white:sample_rate=$sr:duration=$duration:amplitude=1.0:seed=101" \
        -f lavfi -i "anoisesrc=color=white:sample_rate=$sr:duration=$duration:amplitude=1.0:seed=202" \
        -f lavfi -i "aevalsrc='$sn_env':s=$sr:d=$duration" \
        -f lavfi -i "anoisesrc=color=white:sample_rate=$sr:duration=$duration:amplitude=1.0:seed=303" \
        -f lavfi -i "aevalsrc='$hh_env':s=$sr:d=$duration" \
        -f lavfi -i "aevalsrc='$bass':s=$sr:d=$duration" \
        -f lavfi -i "aevalsrc='$pad_l|$pad_r':s=$sr:d=$duration:c=stereo" \
        -filter_complex "\
[0:a]pan=stereo|c0=c0|c1=c0[kick];\
[1:a]pan=stereo|c0=c0|c1=c0[sn_body];\
[2:a][3:a]amerge=inputs=2,aformat=channel_layouts=stereo,highpass=f=1100,lowpass=f=8000[sn_n_raw];\
[4:a]pan=stereo|c0=c0|c1=c0[sn_env];\
[sn_n_raw][sn_env]amultiply[sn_noise];\
[5:a]highpass=f=7500,lowpass=f=15000[hh_n_raw];\
[hh_n_raw][6:a]amultiply,pan=stereo|c0=0.88*c0|c1=1.12*c0[hh];\
[7:a]highpass=f=32,lowpass=f=320:p=2,pan=stereo|c0=c0|c1=c0[bass];\
[8:a]highpass=f=130,lowpass=f=1800,aecho=0.8:0.85:$delay1|$delay2:0.22|0.15[pad];\
[kick][sn_body][sn_noise][hh][bass][pad]amix=inputs=6:duration=first:normalize=0,volume=0.45,afade=t=in:ss=0:d=0.01,afade=t=out:st=$fade_out:d=0.5[out]" \
        -map "[out]" -c:a pcm_s24le -ar "$sr" \
        -metadata title="$title" \
        -metadata artist="Desk32 Demo" \
        -metadata album="Zero-Rights Synthetic Audio" \
        "$out_file"
    or return $status
    echo "生成完了: $out_file"
end

# 1. BPM 80, 96kHz, 24bit, 72s (Fmaj7 -> Em7 -> Dm7 -> Cmaj9)
generate_track "$out_dir/demo_chill_80bpm_96k_24bit.wav" 80 96000 72 \
    "Synthetic Chill Groove 80BPM" \
    87.31 82.41 73.42 65.41 \
    174.61 261.63 329.63 440.00 \
    164.81 246.94 293.66 392.00 \
    146.83 220.00 261.63 349.23 \
    164.81 196.00 246.94 293.66
or exit $status

# 2. BPM 120, 192kHz, 24bit, 64s (Am7 -> Fmaj7 -> Cmaj7 -> G6)
generate_track "$out_dir/demo_120bpm_192k_24bit.wav" 120 192000 64 \
    "Synthetic Groove 120BPM" \
    110.00 87.31 65.41 98.00 \
    220.00 261.63 329.63 392.00 \
    174.61 261.63 329.63 440.00 \
    196.00 246.94 261.63 329.63 \
    196.00 246.94 293.66 329.63
or exit $status

# 3. BPM 140, 48kHz, 24bit, 68.57s (Cm9 -> Abmaj7 -> Fm9 -> G7sus4)
generate_track "$out_dir/demo_140bpm_48k_24bit.wav" 140 48000 68.57 \
    "Synthetic Drive 140BPM" \
    65.41 103.83 87.31 98.00 \
    196.00 233.08 293.66 311.13 \
    155.56 196.00 207.65 261.63 \
    174.61 196.00 207.65 311.13 \
    196.00 261.63 293.66 349.23
or exit $status

# 4. BPM 90, 128kHz, 24bit, 64s (Dm9 -> G13 -> Cmaj9 -> A7b9b13)
generate_track "$out_dir/demo_90bpm_128k_24bit.wav" 90 128000 64 \
    "Synthetic Jazzy 90BPM" \
    73.42 98.00 65.41 110.00 \
    174.61 220.00 261.63 329.63 \
    174.61 220.00 246.94 329.63 \
    164.81 196.00 246.94 293.66 \
    174.61 196.00 233.08 277.18
or exit $status

# 5. BPM 100, 44.1kHz, 24bit, 76.8s (Em9 -> Cmaj7 -> Gmaj7 -> D6)
generate_track "$out_dir/demo_100bpm_44k1_24bit.wav" 100 44100 76.8 \
    "Synthetic Breeze 100BPM" \
    82.41 65.41 98.00 73.42 \
    196.00 246.94 293.66 369.99 \
    164.81 196.00 246.94 261.63 \
    246.94 293.66 369.99 392.00 \
    220.00 246.94 293.66 369.99
or exit $status
