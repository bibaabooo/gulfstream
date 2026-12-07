#!/bin/bash
# Negative controls for the graphics proofs: a deliberately wrong translation must fail the same comparison.
# Run after bench.cmd with W = its work folder (development helper; paths are this PC's). Expected: every mutation
# FAILs except tex_helpers (helper lanes in EXEC: no test can see it, README.md 6); "(must pass)" runs PASS; "(must be refused)" runs are refused by the translator.
W=${W:-C:/gulfstream-work/xl-scratch/shader9/bench}
N=${N:-C:/gulfstream-work/xl-scratch/shader9/neg}
R=${R:-C:/gulfstream-work/xl-shader9/run}
TD=${TD:-$(cd "$(dirname "$0")" && pwd)}
DXC=C:/gulfstream-work/sdk/dxc/bin/x64/dxc.exe
mkdir -p $N
mutate() {  # name test sed-expression gfx-options
  local name=$1 test=$2 expr=$3; shift 3
  sed "$expr" $W/$test.ps.hlsl > $N/$name.hlsl
  if cmp -s $W/$test.ps.hlsl $N/$name.hlsl; then echo "$name: mutation did not apply"; return; fi
  $DXC -nologo -T ps_6_6 -E main -Gis -HV 2021 $N/$name.hlsl -Fo $N/$name.dxil >/dev/null || { echo "$name: compile failed"; return; }
  echo "--- $name"
  $R/xshader_gfxtest.exe $W/$test.vs.dxil $N/$name.dxil $W/$test.vs.host.dxil $W/$test.ps.host.dxil "$@" | grep -v ", 0 channel values differ"
}
# compute: a mutated translation (perl -0 expression over the whole HLSL file) against the host-compiled test; must FAIL
# (test "<name>.aco": the translation of the ACO cook)
cmutate() {  # name test perl-expression [gputest options]
  local name=$1 test=$2 expr=$3; shift 3
  perl -0pe "$expr" $W/$test.auto.hlsl > $N/$name.hlsl
  if cmp -s $W/$test.auto.hlsl $N/$name.hlsl; then echo "$name: mutation did not apply"; return; fi
  local prof=$(grep -o -m1 'dxc -T cs_6_[0-9]' $N/$name.hlsl | cut -d' ' -f3)
  $DXC -nologo -T ${prof:-cs_6_0} -E main -Gis -HV 2021 $N/$name.hlsl -Fo $N/$name.dxil 2>/dev/null >/dev/null || { echo "$name: compile failed"; return; }
  echo "--- $name"
  if $R/xshader_gputest.exe $N/$name.dxil $W/${test%.aco}.host.dxil --dispatch "${GPU_PROOF_GROUPS:-64}" 1 1 "$@" | grep -v adapter; then :; fi
}
# derivatives: the quad lane index wrong (every lane reads as the top-left one)
mutate deriv_lane deriv 's/uint xl_lane = .*/uint xl_lane = 0u;/' --srv 2d --samplers lin --targets f,f
# helper lanes start in EXEC (no exact mask)
mutate tex_helpers tex 's/exec = !IsHelperLane();/exec = true;/' --srv 2d,2darray,r32,3d --samplers lin,point,cmp --consts 1,0 --targets f,f,f,f
# image results under the guard (helpers do not sample: no derivatives across the quad)
mutate tex_guarded tex 's/uint4 \(q[0-9]*\); {/uint4 \1 = 0; if (exec) {/' --srv 2d,2darray,r32,3d --samplers lin,point,cmp --consts 1,0 --targets f,f,f,f
# discard: the valid mask ignored
mutate discard_none discard 's/if (!xl_live) discard;//g' --srv 2d --samplers lin --targets f
# front face: the other bit pattern
mutate mrt_face mrt 's/(xl_in.xl_face ? 0x3f800000u : 0u)/(xl_in.xl_face ? 0u : 0x3f800000u)/' --targets f,f,u --depth
# constant buffer indexed by a vertex value: elements taken 8 bytes apart instead of 16
sed 's/<< (4u & 31u)/<< (3u \& 31u)/' $W/cbidx.vs.hlsl > $N/cbidx_stride.hlsl
$DXC -nologo -T vs_6_0 -E main -Gis -HV 2021 $N/cbidx_stride.hlsl -Fo $N/cbidx_stride.dxil >/dev/null && echo "--- cbidx_stride" &&
    $R/xshader_gfxtest.exe $N/cbidx_stride.dxil $W/cbidx.ps.dxil $W/cbidx.vs.host.dxil $W/cbidx.ps.host.dxil --targets f | grep -v ", 0 channel values differ"
# vertex id: off by one
sed 's/v0 = xl_in.e0.x;/v0 = xl_in.e0.x + 1u;/' $W/vid.vs.hlsl > $N/vid_off.hlsl
$DXC -nologo -T vs_6_0 -E main -Gis -HV 2021 $N/vid_off.hlsl -Fo $N/vid_off.dxil >/dev/null && echo "--- vid_off" &&
    $R/xshader_gfxtest.exe $N/vid_off.dxil $W/vid.ps.dxil $W/vid.vs.host.dxil $W/vid.ps.host.dxil --targets f | grep -v ", 0 channel values differ"
# output modifiers (tests/omod): each one dropped, and the clamp applied before the modifier instead of after it
cmutate omod_mul4 omod 's/ \* asfloat\(0x40800000u\)\)/)/'
cmutate omod_mul2 omod 's/ \* asfloat\(0x40000000u\)\)/)/'
cmutate omod_div2 omod 's/ \* asfloat\(0x3f000000u\)\)/)/'
cmutate omod_clamp_first omod 's/uint (t\d+) = asuint\(asfloat\((t\d+)\) \* asfloat\(0x3f000000u\)\);\n(\s*)uint (t\d+) = asuint\(saturate\(asfloat\(\1\)\)\);/uint $1 = asuint(saturate(asfloat($2)) * asfloat(0x3f000000u));\n$3uint $4 = $1;/'
# FP16 min3 preserves the sign of zero, denormals in preserve mode, and the last NaN payload.
cmutate_required() {
    local log
    log=$(cmutate "$@") || return 1
    printf '%s\n' "$log"
    grep -Fq 'gputest: FAIL' <<<"$log"
}
# Stale fallthrough before the outer header breaks out before the outer latch.
# Anchor the mutation to this fixture's strictly positive enclosing header.
grep -Fq 'if (next >= 0x58u) continue; else break;' "$W/nested_loops.auto.hlsl" || exit 1
cmutate_required nested_stale_target nested_loops 's/next = max\(next, 0x79u\);/next = 0u;/' || exit 1
cmutate_required unsigned_infinite_bound unsigned_loop_bound 's/a >= 4294967296\.0 \? 0xffffffffu/a >= 4294967296.0 ? 0u/' || exit 1
cmutate_required min3_f16_zero min3_f16 's/return xl_half_order\(a\) < xl_half_order\(b\) \? a : b;/return ((a | b) & 0x7fffu) == 0u ? 0u : (xl_half_order(a) < xl_half_order(b) ? a : b);/' --raw u0 || exit 1
cmutate_required min3_f16_flush min3_f16 's/xl_h_daz = false/xl_h_daz = true/' --raw u0 || exit 1
cmutate_required min3_f16_ieee min3_f16 's/xl_h_ieee = false/xl_h_ieee = true/' --raw u0 || exit 1
cmutate_required min3_f16_order min3_f16 's/xl_extrema_f16\(xl_extrema_f16\(a, b, maximum\), c, maximum\)/xl_extrema_f16(xl_extrema_f16(c, b, maximum), a, maximum)/' --raw u0 || exit 1
cmutate_required med3_f16_min med3_f16 's/if \(median && max\(/if (false && max(/' --raw u0 || exit 1
cmutate_required med3_f16_zero med3_f16 's/return a == b \|\| \(\(a \| b\) & 0x7fffu\) == 0u;/return a == b;/' --raw u0 || exit 1
cmutate_required med3_f16_modifiers med3_modifiers_f16 's/return \(r & 0x8000u\) != 0u \? 0u : min\(r, 0x3c00u\);/return r;/' --raw u0 || exit 1
cmutate_required max3_f16_omod max3_f16 's/if \(!clamp_result\) return r;/if (!clamp_result) return f32tof16(2.0 * f16tof32(r));/' --raw u0 || exit 1
cmutate_required min3_f16_clamp min3_clamp_f16 's/if \(!clamp_result\)/if (true)/' --raw u0 || exit 1
# A halfword write must preserve its neighbour, and a read must use the byte offset.
GPU_PROOF_GROUPS=1 cmutate_required lds_sub_overwrite lds_sub_proof 's/\(old & ~mask\) \| bits/bits/' || exit 1
GPU_PROOF_GROUPS=1 cmutate_required lds_sub_read_offset lds_sub_proof 's/\(\(address & 3u\) \* 8u\)/0u/' || exit 1
# LDS past the allocation (tests/lds_bounds, lds_sub_bounds; translator 52): the old clamps to the last dword, and the
# array sized by the declared bytes instead of the 1 KiB allocation block, must each change the output.
GPU_PROOF_GROUPS=4 cmutate_required lds_bounds_load_clamp lds_bounds 's/xl_lds\[min\((.*?), 256u\)\]/xl_lds[min($1, 255u)]/g' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required lds_bounds_atomic_clamp lds_bounds 's/xl_lds\[min\((.*?), 257u\)\]/xl_lds[min($1, 255u)]/g; s/ if \([^;]*? >= 256u\) \w+ = 0u;//g' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required lds_bounds_atomic_old lds_bounds 's/ if \([^;]*? >= 256u\) \w+ = 0u;//g' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required lds_bounds_atomic_zero_cell lds_bounds 's/xl_lds\[min\((.*?), 257u\)\]/xl_lds[min($1, 256u)]/g' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required lds_bounds_declared lds_bounds 's/xl_lds\[256 \+ 2\]/xl_lds[64 + 2]/; s/256u/64u/g; s/257u/65u/g' || exit 1
GPU_PROOF_GROUPS=1 cmutate_required lds_sub_bounds_declared lds_sub_bounds 's/address <= 1024u && bytes <= 1024u/address <= 256u \&\& bytes <= 256u/' || exit 1
GPU_PROOF_GROUPS=1 cmutate_required lds_sub_bounds_clamp lds_sub_bounds 's/if \(!xl_lds_sub_valid\(address, bytes\)\) return 0u;\s*return \(xl_lds\[address >> 2\]/return (xl_lds[min(address >> 2, 255u)]/' || exit 1
# translator 109 (s_flbit_i32_b64, shader_test flbit64): the low dword's count without the 32, and the halves exchanged
GPU_PROOF_GROUPS=1 cmutate_required flbit64_low flbit64 's/ \| 0x20u;/;/g' || exit 1
GPU_PROOF_GROUPS=1 cmutate_required flbit64_halves flbit64 's/xl_ffbh\(s10\)/xl_ffbh(s11_x)/; s/xl_ffbh\(s11\)/xl_ffbh(s10)/; s/s11_x/s11/' || exit 1
# translator 52 (unread_on_edge, tests/unread_proof): the other arm made to pass its guard with a nonzero s41 stores
# into groups 2 and 3, which the reference leaves untouched; the guard of the record arm inverted stores nothing
GPU_PROOF_GROUPS=4 cmutate_required unread_else_arm unread_proof 's/s24 = 0u;\n(\s*)s25 = 0u;/s24 = 0xffffffffu;\n$1s25 = 0xffffffffu; s41 = 1u;/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required unread_guard unread_proof 's/uint (t1) = scc \? 0xffffffffu : 0u;/uint $1 = scc ? 0u : 0xffffffffu;/' || exit 1
# Translator 71: admitting the arm without a record writes into groups 2 and 3. The inverted guard also skips groups 0 and 1.
GPU_PROOF_GROUPS=4 cmutate_required guarded_else_arm guarded_table 's/(s_mov_b64 vcc, 0\n\s*vcc = )false;/${1}true;/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required guarded_guard guarded_table 's/if \(!vcc\) \{ next/if (vcc) { next/' || exit 1
# A repeated comparison selects the arm's scalar definition. Substitute the
# other arm's value while keeping both paths and their stores intact.
GPU_PROOF_GROUPS=4 cmutate_required pathsens_number_other pathsens_number 's/v1 = s40;/v1 = 0x31u;/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required pathsens_table_other pathsens_table 's/v1 = s48;/v1 = 0x31u;/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required pathsens_field_other pathsens_masked_field 's/v1 = s40;/v1 = 0x31u;/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required pathsens_split_other pathsens_split 's/v1 = s48;/v1 = s7;/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required pathsens_duplicate_other pathsens_duplicate 's/s48 = 0x4567def0u;/s48 = 0x1234abcdu;/' || exit 1
# translator 109: the same proofs in the wave model, and the popcount program in its per-lane form: the other path's value
GPU_PROOF_GROUPS=4 cmutate_required pathsens_number_wave_other pathsens_number_wave 's/v1\[l\] = s40;/v1[l] = 0x31u;/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required pathsens_table_wave_other pathsens_table_wave 's/v1\[l\] = s48;/v1[l] = 0x31u;/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required pathsens_duplicate_wave_other pathsens_duplicate_wave 's/s48 = 0x4567def0u;/s48 = 0x1234abcdu;/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required pathsens_popcount_other pathsens_popcount 's/v1_0 = s40;/v1_0 = 0x31u;/' || exit 1
# translator 52 (tests/pctable.hlsl): program tables read through vector registers. The second dwordx4 read at the
# first one's offset (inst_offset dropped), the single dword read from the other pair's table (displacement wrong),
# and the ACO cook's index * 36 path reading the next dword
GPU_PROOF_GROUPS=4 cmutate_required pctable_inst_offset pctable 's/(xl_program\d+\[\(t\d+ >> 2\) \+ )4u\]/${1}0u]/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required pctable_displacement pctable 's/xl_program0\[\(t(\d+) >> 2\) \+ 0u\]/xl_program1[(t$1 >> 2) + 0u]/' || exit 1
GPU_PROOF_GROUPS=4 cmutate_required pctable_aco_dword pctable.aco 's/\(v1 >> 2\) \+ 1u\]/(v1 >> 2) + 2u]/' || exit 1
# translator 52 (tests/imgstore1d.hlsl): the 1D store at the next texel, and with its first two channels swapped
# (translator 104: the store has channel-class twins, both arms are moved; its words are staged in xl_tw)
GPU_PROOF_GROUPS=4 cmutate_required imgstore1d_texel imgstore1d 's/(xl_p\d+_u\d+(?:_i)?\[v\d+)\] = /$1 ^ 1u] = /g' --tex1d || exit 1
GPU_PROOF_GROUPS=4 cmutate_required imgstore1d_channels imgstore1d 's/xl_tw = uint4\((v\d+), (v\d+),/xl_tw = uint4($2, $1,/' --tex1d || exit 1
GPU_PROOF_GROUPS=1 cmutate_required d16_uint_view_high d16_uint_view 's/(uint t\d+ = v2) & 0xffffu;/$1 >> 16u;/' --typed-uav 0 57 || exit 1
GPU_PROOF_GROUPS=1 cmutate_required d16_uint_padding d16_uint_view 's/(= uint4\(t\d+, 0u, 0u, )0u\)/${1}1u)/' --typed-uav 0 12 || exit 1
GPU_PROOF_GROUPS=1 cmutate_required d16_four_order d16_uint_four 's/uint4\(t0, t1, t2, t3\)/uint4(t0, t2, t1, t3)/' --typed-uav 0 12 || exit 1
# Taking the record path with the guard clear must change the depth or a color target.
sed 's/if (!vcc) { next/if (vcc) { next/' "$W/guarded_mrt_budget.auto.hlsl" > "$N/guarded_mrt_budget_guard.hlsl"
cmp -s "$W/guarded_mrt_budget.auto.hlsl" "$N/guarded_mrt_budget_guard.hlsl" && exit 1
$DXC -nologo -T ps_6_6 -E main -Gis -HV 2021 "$N/guarded_mrt_budget_guard.hlsl" -Fo "$N/guarded_mrt_budget_guard.dxil" || exit 1
echo "--- guarded_mrt_budget_guard"
budget_result=$("$R/xshader_gfxtest.exe" "$W/guarded_mrt.vs.dxil" "$N/guarded_mrt_budget_guard.dxil" "$W/guarded_mrt.vs.dxil" "$W/guarded_mrt.host.dxil" --targets 29,28,28,28,34,28 --depth --consts 0)
printf '%s\n' "$budget_result"
grep -Fq 'gfxtest: FAIL' <<<"$budget_result" || exit 1
GPU_PROOF_GROUPS=1 cmutate_required high_mask_wrong_lanes high_mask 's/0xa0000000u/0x40000000u/g' || exit 1
# Freeze only the read. A lane can still recover its own value if both accesses use the same cell.
cmutate_required register_bank_wrong_lane register_bank 's/v65\[l\] \+ v2\[l\]/v65[0u] + v2[l]/g' || exit 1
# Preserve both resource declarations. Change only the value delivered to the volume.
sed -E '/xl_p1_u1\[uint3/s/= float4\(.*\);/= float4(1, 1, 1, 1);/' "$W/lds_volume.auto.hlsl" > "$N/volume_store.hlsl"
cmp -s "$W/lds_volume.auto.hlsl" "$N/volume_store.hlsl" && exit 1
"$DXC" -nologo -T cs_6_0 -E main -Gis -HV 2021 "$N/volume_store.hlsl" -Fo "$N/volume_store.dxil" || exit 1
echo "--- volume_store"
"$R/xshader_gputest.exe" --volume-proof "$N/volume_store.dxil" > "$N/volume_store.log"
[ $? -eq 1 ] && grep -Fq '32 of 32 halfwords differ' "$N/volume_store.log" || exit 1
cat "$N/volume_store.log"
GPU_PROOF_GROUPS=16 cmutate_required group_base_stride group_index.aco 's/<< \(6u & 31u\)/<< (5u & 31u)/' || exit 1
cmutate_required packed_literal_halves packed_literal.aco 's/0xba803500u/0x3500ba80u/g' || exit 1
cmutate_required paired_cube_face paired_cube 's/asuint\(xl_cubeid\(/asuint(1.0f + xl_cubeid(/' --cube-t1 --raw u0 --sampler-source "$W/paired_cube.auto.hlsl" || exit 1
# Keep each UAV declaration compatible with the view. Numeric conversion of
# the register words in the float arm must disagree with the packed texel oracle.
# (translator 104: the store's words are staged in xl_tw)
sed 's/= asfloat(xl_tw)/= float4(xl_tw)/' "$W/volume_class.auto.hlsl" > "$N/volume_numeric.hlsl"
cmp -s "$W/volume_class.auto.hlsl" "$N/volume_numeric.hlsl" && exit 1
"$DXC" -nologo -T cs_6_0 -E main -Gis -HV 2021 "$N/volume_numeric.hlsl" -Fo "$N/volume_numeric.dxil" || exit 1
echo "--- volume_numeric"
"$R/xshader_gputest.exe" --volume-classes "$N/volume_numeric.dxil" > "$N/volume_numeric.log"
[ $? -eq 1 ] && grep -Fq 'gputest: FAIL' "$N/volume_numeric.log" || exit 1
cat "$N/volume_numeric.log"
echo "--- volume_threshold_native"
"$R/xshader_gputest.exe" --volume-thresholds "$W/volume_thresholds.native.dxil" host > "$N/threshold_native.log"
[ $? -eq 1 ] && grep -Fq 'gputest: FAIL' "$N/threshold_native.log" || exit 1
cat "$N/threshold_native.log"
# Bypass only the packed conversion: the half-step at 0.5 disagrees on the RTX.
sed 's/xl_unorm_1010102(value)/value/g' "$W/volume_class.auto.hlsl" > "$N/volume_unorm_native.hlsl"
cmp -s "$W/volume_class.auto.hlsl" "$N/volume_unorm_native.hlsl" && exit 1
"$DXC" -nologo -T cs_6_0 -E main -Gis -HV 2021 "$N/volume_unorm_native.hlsl" -Fo "$N/volume_unorm_native.dxil" || exit 1
echo "--- volume_unorm_native"
"$R/xshader_gputest.exe" --volume-classes "$N/volume_unorm_native.dxil" > "$N/volume_unorm_native.log"
[ $? -eq 1 ] && grep -Fq 'gputest: FAIL' "$N/volume_unorm_native.log" || exit 1
cat "$N/volume_unorm_native.log"

"$R/xstest.exe" --volume-integer-mutation > "$N/volume_integer.log" || {
    cat "$N/volume_integer.log"
    exit 1
}
for edge in '17:18 of 18' '3:36 of 36' '62:3 of 9' '42:9 of 9'; do
    format=${edge%:*}
    counts=${edge#*:}
    echo "--- volume_integer_format_${format} (mutation must differ)"
    for path in static volatile ring; do
        grep -Fx "volume integer $path format $format: $counts channels differ from the CPU reference (PASS)" \
             "$N/volume_integer.log" || exit 1
    done
done


# offline graphics: a mutated pixel translation of an offline pipeline (perl -0 expression), drawn with its vertex
# translation against the host-compiled pair; must FAIL
omutate() {  # name test perl-expression gfx-options
  local name=$1 test=$2 expr=$3; shift 3
  perl -0pe "$expr" $W/$test.ofl.ps.hlsl > $N/$name.hlsl
  if cmp -s $W/$test.ofl.ps.hlsl $N/$name.hlsl; then echo "$name: mutation did not apply"; return; fi
  local prof=$(grep -o -m1 'dxc -T ps_6_[0-9]' $W/$test.ofl.ps.hlsl | cut -d' ' -f3)
  $DXC -nologo -T $prof -E main -Gis -HV 2021 $N/$name.hlsl -Fo $N/$name.dxil >/dev/null 2>&1 || { echo "$name: compile failed"; return; }
  echo "--- $name"
  local L=""; [ -f $W/$test.ofl.layout ] && L=$(cat $W/$test.ofl.layout)
  if [ -n "$L" ]; then set -- "$@" --layout0 "$L"; fi
  $R/xshader_gfxtest.exe $W/$test.ofl.vs.dxil $N/$name.dxil $W/$test.vs.host.dxil $W/$test.ps.host.dxil "$@" | grep -v ", 0 channel values differ"
}
# 16-bit interpolation (tests/gfx/interp16, interp16n): the other rounding, vertices 1 and 2 exchanged, the other
# barycentrics (perspective for the noperspective input), the other half of the register
omutate i16_round interp16 's/= xl_f16_rtz\(asfloat/= xl_f16_rne(asfloat/g' --targets f,f
omutate i16n_round interp16n 's/= xl_f16_rne\(asfloat/= xl_f16_rtz(asfloat/g' --targets f,f
omutate i16_vertex interp16 's/GetAttributeAtVertex\((xl_in\.r\d+), 1\)/GetAttributeAtVertex($1, 9)/g; s/GetAttributeAtVertex\((xl_in\.r\d+), 2\)/GetAttributeAtVertex($1, 1)/g; s/GetAttributeAtVertex\((xl_in\.r\d+), 9\)/GetAttributeAtVertex($1, 2)/g' --targets f,f
omutate i16_bary interp16 's/xl_in\.xl_bary4\)\)/xl_in.xl_bary1))/g' --targets f,f
# high halves of packed parameters (tests/gfx/interp16h): the low half read instead
omutate i16h_low interp16h 's/\.([xyzw])\) >> 16\)/.$1))/g' --targets f,f
# s_bfm with register operands (tests/bfm): the offset ignored, the count one larger
cmutate bfm_offset bfm 's/(s_bfm_b32[^\n]*\n(?:[^\n]*\n){4}\s*s\d+ = t\d+) << \(t\d+ & 31u\);/$1;/g'
cmutate bfm_count bfm 's/(s_bfm_b32[^\n]*\n\s*uint t\d+ = s\d+ & 0x1fu;\n\s*uint t\d+ = 1u << )\((t\d+) & 31u\)/$1(($2 + 1u) & 31u)/g'
# Wave32 uses VCC_HI as an independent compare mask. Read the other predicate instead.
cmutate wave32_vcchi_lo wave32_vcchi 's/\(vcc_hi >> \(l\)\)/(vcc_lo >> (l))/g'
cmutate wave32_vcchi_lo_aco wave32_vcchi.aco 's/\(vcc_hi >> \(l\)\)/(vcc_lo >> (l))/g'
# A fixed sampler's VCC_LO word selects linear filtering. Use the point-filter word instead.
echo '--- sampler_vcc64_point'
sed 's/18500000 00000000/14000000 00000000/' "$W/sampler_vcc64.aco.wave.hlsl" > "$N/sampler_vcc64_point.hlsl"
if cmp -s "$W/sampler_vcc64.aco.wave.hlsl" "$N/sampler_vcc64_point.hlsl"; then
    echo 'sampler_vcc64_point: mutation did not apply'
    exit 1
fi
if "$R/xshader_gputest.exe" "$W/sampler_vcc64.aco.wave.dxil" "$W/sampler_vcc64.host.dxil" \
    --dispatch 64 1 1 --sample-t1 --sampler-source "$N/sampler_vcc64_point.hlsl"; then
    echo 'sampler_vcc64_point: point filtering unexpectedly matched'
    exit 1
fi
# The linear sampler shares a hash bucket with a point sampler. A lookup must compare
# the complete key and continue probing. Removing the real entry must count misses.
cmutate runtime_sampler_hash_only runtime_samplers.aco 's/all\(xl_sampler_table\.Load4\(offset\) == words\)/true/' --runtime-samplers
echo '--- runtime_sampler_lookup_missing'
if "$R/xshader_gputest.exe" "$W/runtime_samplers.aco.wave.dxil" "$W/runtime_samplers.host.dxil" \
    --dispatch 64 1 1 --runtime-samplers --omit-runtime-sampler 32 > "$N/runtime_sampler_lookup_missing.log" 2>&1; then
    echo 'runtime_sampler_lookup_missing: the fallback unexpectedly matched'
    exit 1
fi
cat "$N/runtime_sampler_lookup_missing.log"
if ! grep -F 'runtime sampler misses 32 (expected 32)' "$N/runtime_sampler_lookup_missing.log" ||
   ! grep -F 'gputest: FAIL' "$N/runtime_sampler_lookup_missing.log"; then
    echo 'runtime_sampler_lookup_missing: expected a counted miss and numerical mismatch'
    exit 1
fi
echo '--- runtime_sampler_contract (must be refused)'
if "$R/xshader.exe" translate "$W/runtime_samplers.cdxil" -o "$N/runtime_sampler_contract.hlsl" > "$N/runtime_sampler_contract.log" 2>&1 ||
   ! grep -F 'immediate sampler word s24 is not a constant (it holds data)' "$N/runtime_sampler_contract.log"; then
    echo 'runtime_sampler_contract: expected refusal with the lookup disabled'
    exit 1
fi
cat "$N/runtime_sampler_contract.log"
echo '--- runtime_sampler_unknown_word (must be refused)'
cp "$W/runtime_samplers.cdxil" "$N/runtime_sampler_unknown_word.cdxil" || exit 1
python "$TD/patch_compute.py" "$N/runtime_sampler_unknown_word.cdxil" dc:00C20102:00E20102 - || exit 1
if "$R/xshader.exe" translate "$N/runtime_sampler_unknown_word.cdxil" --runtime-samplers \
    -o "$N/runtime_sampler_unknown_word.hlsl" > "$N/runtime_sampler_unknown_word.log" 2>&1 ||
   ! grep -F 'immediate sampler word s28 is not a constant (it holds nothing known' "$N/runtime_sampler_unknown_word.log"; then
    echo 'runtime_sampler_unknown_word: expected refusal of an uninitialised key word'
    exit 1
fi
cat "$N/runtime_sampler_unknown_word.log"
# Keep the low dword zero and give the upper scalar a nonzero value.
cmutate wave32_scalar_pair_high wave32_scalar_pair.aco 's/(s_mov_b64 s\[18:19\], 0[^\n]*\n\s*s18 = 0u;\n\s*s19 = )0u;/${1}1u;/'
# A heap waterfall must use the selected byte offset. Swap the two descriptor slots.
cmutate heapaddr_slot heapaddr.aco 's/(ResourceDescriptorHeap\[NonUniformResourceIndex\()(xl_d\d+ >> 5)/$1($2 ^ 3u)/' --raw t0,t1
# (translator 74) tbuffer 16_16_SNORM at a byte offset through the raw-edited heap descriptor (offline, no record):
# the halves sign-extended, the view's end reading 0, the second channel two bytes on
GPU_PROOF_GROUPS=32 cmutate_required heaptbuf16_sign heaptbuf16.aco 's/\(uint\)\(\(int\)(t\d+) >> \(0x10u & 31u\)\)/($1 >> (0x10u & 31u))/g' --raw t0,t1,u0 || exit 1
GPU_PROOF_GROUPS=32 cmutate_required heaptbuf16_end heaptbuf16.aco 's/(xl_hv\d+\[)(t\d+) >> 2\]/$1($2 & 0x3ffcu) >> 2]/g' --raw t0,t1,u0 || exit 1
GPU_PROOF_GROUPS=32 cmutate_required heaptbuf16_half heaptbuf16.aco 's/(uint t\d+ = v\d+ \+ )2u;/${1}0u;/' --raw t0,t1,u0 || exit 1
# A high dword of 1 + carry is a different address. Refuse the patched native program.
echo '--- heapaddr_high (must be refused)'
cp "$W/heapaddr.cdxil" "$N/heapaddr_high.cdxil" || exit 1
python "$TD/patch_compute.py" "$N/heapaddr_high.cdxil" 7c:8005FD80:8005FD81 - || exit 1
if "$R/xshader.exe" translate "$N/heapaddr_high.cdxil" -o "$N/heapaddr_high.hlsl" >"$N/heapaddr_high.log" 2>&1 ||
   ! grep -F 'holds a table, heap or buffer pointer' "$N/heapaddr_high.log"; then
  echo 'heapaddr_high: expected opaque pointer refusal'
  exit 1
fi
# Descriptor values parked in VCC and moved through the XOR swap.
translate_compute_patch() {
  local test=$1 name=$2 patch=$3; shift 3
  cp "$W/$test.cdxil" "$N/$name.cdxil" || return 1
  python "$TD/patch_compute.py" "$N/$name.cdxil" "$patch" - || return 1
  "$R/xshader.exe" translate "$N/$name.cdxil" -o "$N/$name.hlsl" "$@" >"$N/$name.log" 2>&1
}
echo '--- descmoves_count'
translate_compute_patch descmoves descmoves_count 48:00003FFF:000003FF --dxil "$N/descmoves_count.dxil" || exit 1
if "$R/xshader_gputest.exe" "$N/descmoves_count.dxil" "$W/descmoves.host.dxil" --dispatch 32 1 1 --stride 0 16 >"$N/descmoves_count.gpu" 2>&1 ||
   ! grep -Eq '[1-9][0-9]* differ' "$N/descmoves_count.gpu"; then
  echo 'descmoves_count: expected a numerical mismatch'
  exit 1
fi
cat "$N/descmoves_count.gpu"
echo '--- descmoves_intermediate_scc (must be refused)'
if translate_compute_patch descmoves descmoves_intermediate_scc 54:BF800000:8507809F ||
   ! grep -F 'SCC read after an instruction whose condition result is not modelled yet' "$N/descmoves_intermediate_scc.log"; then
  echo 'descmoves_intermediate_scc: expected opaque intermediate SCC refusal'
  exit 1
fi
echo '--- descmoves_mask (must be refused)'
if translate_compute_patch descmoves descmoves_mask 4c:BE84038D:BF860000 --model wave ||
   ! grep -F 'VCC used as a lane mask while its descriptor bits are unknown' "$N/descmoves_mask.log"; then
  echo 'descmoves_mask: expected descriptor word as mask refusal'
  exit 1
fi
# Translator 55 exchanges (tests/descswap64): 64-bit pairs, VCC as one side, vector instructions between the XORs.
# The high dwords not exchanged, the cook's SCC of the last XOR taken as false: both must change the output.
GPU_PROOF_GROUPS=32 cmutate_required descswap64_pair_hi descswap64 's/(s8 = vcc_lo;\n\s*s9 = )vcc_hi;/${1}vcc_lo;/' --stride 0 16 || exit 1
GPU_PROOF_GROUPS=32 cmutate_required descswap64_cook_scc descswap64.aco 's/(uint (t\d+) = s12 \| s13;\n\s*scc = )\2 != 0u;/${1}false;/' --stride 0 16 || exit 1
# An instruction between the XORs that reads one side (v_add_nc_u32 v2, s8, v0), or SCC (s_cselect_b32 s6, 31, 0):
# no exchange; the XOR of a descriptor word is refused.
for c in reads_side:4c:4A040081:4A040008 scc_between:54:BF800000:8506809F; do
  name=descswap64_${c%%:*}
  echo "--- $name (must be refused)"
  if translate_compute_patch descswap64 $name ${c#*:} ||
     ! grep -F 'read as data but it holds a descriptor word' "$N/$name.log"; then
    echo "$name: expected the descriptor XOR refusal"
    exit 1
  fi
done
echo '--- sccspill_zero'
translate_compute_patch sccspill sccspill_zero 48:000100FD:00010080 --dxil "$N/sccspill_zero.dxil" || exit 1
if "$R/xshader_gputest.exe" "$N/sccspill_zero.dxil" "$W/sccspill.host.dxil" --dispatch 32 1 1 --stride 0 16 >"$N/sccspill_zero.gpu" 2>&1 ||
   ! grep -Eq '[1-9][0-9]* differ' "$N/sccspill_zero.gpu"; then
  echo 'sccspill_zero: expected a numerical mismatch'
  exit 1
fi
cat "$N/sccspill_zero.gpu"
echo '--- sccspill_unknown (must be refused)'
if translate_compute_patch sccspill sccspill_unknown 40:87068106:87068104 ||
   ! grep -F 'SCC read after an instruction whose condition result is not modelled yet' "$N/sccspill_unknown.log"; then
  echo 'sccspill_unknown: expected opaque SCC refusal'
  exit 1
fi
# Formatted d16 stores: interpret half bits as float32 bits or use the low word for the second channel.
cmutate bufstore16_bits bufstore16.aco 's/(buffer_store_format_d16_x v[^\n]*\n[^\n]*\n\s*uint t\d+ = )asuint\(f16tof32\((t\d+) & 0xffffu\)\)/$1$2/' --typed-uav 0 54 --typed-uav 1 10
cmutate bufstore16_hi bufstore16_uint.aco 's/(buffer_store_format_d16_xyzw[^\n]*\n[^\n]*\n\s*uint t\d+ = v\d+) >> \(0x10u & 31u\)/$1 \& 0xffffu/' --typed-uav 0 57 --typed-uav 1 12
# earlier features: 16-bit arithmetic rounded toward zero instead of to nearest even (tests/half16); an atomic of the
# other kind (tests/atomics); the carry-in of v_add_co_ci ignored (tests/carry)
cmutate half16_round half16 's/= xl_f16_rne\(/= xl_f16_rtz(/g'
cmutate atomics_kind atomics 's/InterlockedMax\(/InterlockedMin(/'
cmutate carry_in carry 's/(v_add_co_ci_u32[^\n]*\n(?:[^\n]*\n){2}\s*uint t\d+ = )vcc \? 1u : 0u;/${1}0u;/'
# static samplers exchanged (tests/gfx/samplers: two static samplers that differ in filter), d16 sampling results
# truncated instead of rounded (tests/gfx/half)
mutate samplers_static samplers 's/SampleLevel(xl_ss1,/SampleLevel(xl_ss2,/; s/SampleLevel(xl_ss2, float2(asfloat(v8)/SampleLevel(xl_ss1, float2(asfloat(v8)/' --srv 2d,r32 --targets f,f \
  --imm "$(cygpath -w $W/samplers.vs.hlsl),$(cygpath -w $N/samplers_static.hlsl)"
mutate half_d16 half 's/= xl_f16_rne(/= xl_f16_rtz(/g' --srv 2d --samplers lin,point --targets f,f
# mesh: a mutated translation of a mesh shader (perl -0 expression), drawn with the translated pixel shader against the
# host-compiled pair; must FAIL
mmutate() {  # name test perl-expression gfx-options
  local name=$1 test=mesh_$2 expr=$3; shift 3
  perl -0pe "$expr" $W/$test.ofl.vs.hlsl > $N/$name.hlsl
  if cmp -s $W/$test.ofl.vs.hlsl $N/$name.hlsl; then echo "$name: mutation did not apply"; return; fi
  local prof=$(grep -o -m1 'dxc -T ms_6_[0-9]' $W/$test.ofl.vs.hlsl | cut -d' ' -f3)
  $DXC -nologo -T $prof -E main -Gis -HV 2021 $N/$name.hlsl -Fo $N/$name.dxil >/dev/null 2>&1 || { echo "$name: compile failed"; return; }
  echo "--- $name"
  $R/xshader_gfxtest.exe $N/$name.dxil $W/$test.ofl.ps.dxil $W/$test.ms.host.dxil $W/$test.ps.host.dxil "$@" | grep -v ", 0 channel values differ"
}
# Mesh output compaction must preserve the exported channels.
mmutate wide_exports_component wide_exports 's/(xl_v\[xl_tid\.x\]\.r1\.x = asfloat\()[tv]\d+\);/${1}0u);/' --mesh 1
# synthetic descriptor words (tests/mesh/dims): base level 1 instead of 0, width without the -1, height one row higher
mmutate dims_base dims 's/return \(\(m - 1u\) & 0xfu\) << 16;/return ((m - 1u) \& 0xfu) << 16 | 1u << 12;/' --srv 1d,1dv,null1d,2d --targets f,u --mesh 1
mmutate dims_width dims 's/uint w1 = w - 1u, h1 = h - 1u;/uint w1 = w, h1 = h - 1u;/' --srv 1d,1dv,null1d,2d --targets f,u --mesh 1
mmutate dims_height dims 's/\(h1 & 0xffffu\) << 14/(h1 \& 0xffffu) << 15/' --srv 1d,1dv,null1d,2d --targets f,u --mesh 1
# the null test of a descriptor (tests/mesh/nulltest): word 1 of a null view not 0 (the test misses it), the test made
# on word 0 instead of word 1 (0 in every synthetic descriptor: every view looks null)
mmutate null_word1 nulltest 's/if \(w == 0u\) return 0u;/if (w == 0u) return k == 1u ? 1u << 20 : 0u;/' --srv 1d,1dv,null1d,2d --targets f,u --mesh 1
mmutate null_word0 nulltest 's/(s_cmp_eq_i32 s5, 0\n[^\n]*)xl_descword\(1u,/$1xl_descword(0u,/' --srv 1d,1dv,null1d,2d --targets f,u --mesh 1
# resources from the descriptor heap (tests/heap, tests/mesh/heap): the constant buffer read at the neighbouring
# element; the 2D texture taken at the index of another 2D texture
cmutate heap_cb heap 's/(xl_hv\d+)\[15u\]/${1}[14u]/' --raw t0,u0 --typed 1 42  # (C.c[3].w read as C.c[3].z: the dword below)
mmutate heap_index heap 's/\(xl_d20 >> 5\)/((xl_d20 >> 5) + 3u)/g' --srv 2d,1d,2darray,r32 --targets f,u --consts 0,1 --mesh 1
# two heap views of different kinds loaded into the same registers (tests/mesh/heapreuse): the array read through the
# 2D view's descriptor (what one resource for both registers would mean)
mmutate heapreuse_one heapreuse 's/(Texture2DArray<float4> xl_hv\d+ = ResourceDescriptorHeap\[NonUniformResourceIndex\()xl_d4( >> 5)?\)/${1}0u)/g' --srv 2d,2darray --targets f,u --consts 0,1 --mesh 1
mmutate heapreuse_u_one heapreuse_u 's/(Texture2DArray<float4> xl_hv\d+ = ResourceDescriptorHeap\[NonUniformResourceIndex\()xl_d4( >> 5)?\)/${1}0u)/g' --srv 2d,2darray --targets f,u --consts 0,1 --mesh 1
# a heap sampler loaded over the first words of a dead image (tests/mesh/heapreload): the sampler at the other index
mmutate heapreload_index heapreload 's/SamplerDescriptorHeap\[NonUniformResourceIndex\(xl_d4\)\]/SamplerDescriptorHeap[NonUniformResourceIndex(xl_d4 ^ 1u)]/' --srv 2d,2darray --samplers lin,point --targets f,u --consts 0,1 --mesh 1
# heap views and samplers in the pixel stage (tests/gfx/heaptex): the implicit-LOD sample with the other heap sampler
mutate heaptex_sampler heaptex 's/NonUniformResourceIndex(xl_d24)\]; q\([0-9]*\) = asuint(xl_ht.Sample(/NonUniformResourceIndex(xl_d20)]; q\1 = asuint(xl_ht.Sample(/' --srv 2d,2darray --samplers lin,point --consts 0,1 --targets f,f
# image_get_lod (tests/gfx/getlod): the clamped level computed unclamped; the two levels exchanged
mutate getlod_unclamped getlod 's/\.CalculateLevelOfDetail(/.CalculateLevelOfDetailUnclamped(/g' --srv 2d --samplers lin,point --targets f,f
mutate getlod_swap getlod 's/, 0.0, 0.0)); }/, 0.0, 0.0).yxzw); }/' --srv 2d --samplers lin,point --targets f,f
# 16-bit image addresses (tests/gfx/a16): the high halves read as the low ones; the bias's half read as a float
mutate a16_halves a16 's/ >> (0x10u \& 31u);/ >> (0u \& 31u);/' --srv 2d,2darray --samplers lin,point --targets f,f
mutate a16_bias a16 's/uint \(t[0-9]*\) = asuint(f16tof32(v16 \& 0xffffu));/uint \1 = v16;/' --srv 2d,2darray --samplers lin,point --targets f,f
# Packed integer addresses: reuse x for y, discard the array layer, or ignore the NSA register for z.
omutate load3d_a16_y load3d_a16 's/(image_load(?:_mip)?[^\n]*\n\s*uint t\d+ = v\d+ & 0xffffu;\n\s*uint t\d+ = v\d+) >> \(0x10u & 31u\)/$1 \& 0xffffu/g' --srv 3d,2darray --targets f,f
omutate load3d_a16_layer load3d_a16 's/(image_load_mip[^\n]*\n[^\n]*\n[^\n]*\n\s*uint t\d+ = )v\d+ & 0xffffu;/${1}0u;/g' --srv 3d,2darray --targets f,f
omutate load3d_a16_nsa w32_load3d_a16 's/(image_load[^\n]*\n\s*uint t\d+ = (v\d+) & 0xffffu;\n[^\n]*\n\s*uint t\d+ = )v\d+( & 0xffffu;)/$1$2$3/' --srv 3d,2darray --targets f,f
# a heap copy kept across a reload (tests/heapcopy, ACO cook): the copy read at the reloaded index
cmutate heapcopy_reloaded heapcopy.aco 's/ResourceDescriptorHeap\[NonUniformResourceIndex\(xl_d65784 >> 5\)\]/ResourceDescriptorHeap[NonUniformResourceIndex(xl_d12 >> 5)]/' --raw t0,u0 --typed 1 42
# samplers taken by their words in offline programs whose metadata names no static sampler (tests/gfx/samplers_ns,
# tex_ns, cook nostatic=1): two of them exchanged; the one sampler's words with linear instead of point filtering
omutate samplers_ns_static samplers_ns 's/SampleLevel\(xl_ss1,/SampleLevel(xl_ssX,/; s/SampleLevel\(xl_ss2,/SampleLevel(xl_ss1,/; s/SampleLevel\(xl_ssX,/SampleLevel(xl_ss2,/' --srv 2d,r32 --targets f,f \
  --imm "$(cygpath -w $W/samplers_ns.ofl.vs.hlsl),$(cygpath -w $N/samplers_ns_static.hlsl)"
omutate tex_ns_words tex_ns 's/hardware words 00003009 00fff000 14000000/hardware words 00003009 00fff000 14500000/' --srv 2d,2darray,r32,3d --samplers lin,point,cmp --consts 1,0 --targets f,f,f,f \
  --imm "$(cygpath -w $W/tex_ns.ofl.vs.hlsl),$(cygpath -w $N/tex_ns_words.hlsl)"
# The same table feeds the vertex shader's opaque black and the pixel shader's
# opaque white and transparent black. Both mutations must reach GPU readback.
immediate_negative() {
    local label=$1 source=$2; shift 2
    local log layout=()
    [ ! -s "$W/immediate_window.ofl.layout" ] || layout=(--layout0 "$(cat "$W/immediate_window.ofl.layout")")
    echo "--- $label"
    log=$("$R/xshader_gfxtest.exe" "$W/immediate_window.ofl.vs.dxil" "$W/immediate_window.ofl.ps.dxil" \
        "$W/immediate_window.vs.host.dxil" "$W/immediate_window.ps.host.dxil" --srv 2d --targets f,f --imm-window \
        --samplers borderblack,borderwhite,borderclear \
        --imm "$(cygpath -w "$W/immediate_window.ofl.vs.hlsl"),$(cygpath -w "$source")" "${layout[@]}" "$@") && return 1
    printf '%s\n' "$log"
    grep -Fq 'gfxtest: FAIL' <<<"$log"
}
immediate_negative immediate_wrong_slot "$W/immediate_window.ofl.ps.hlsl" --imm-wrong-slot || exit 1
sed '/hardware words/s/ 80000000$/ 00000000/' "$W/immediate_window.ofl.ps.hlsl" > "$N/immediate_wrong_state.hlsl"
if cmp -s "$W/immediate_window.ofl.ps.hlsl" "$N/immediate_wrong_state.hlsl"; then
    echo 'immediate_wrong_state: mutation did not apply'
    exit 1
fi
immediate_negative immediate_wrong_state "$N/immediate_wrong_state.hlsl" || exit 1
# Exercise the binding policy with the SDK shaders and the independently
# specified dynamic sampler reference from the full bench.
sampler_equivalence() {
    local vertex=$1 pixel=$2
    local layout=()
    [ ! -s "$W/sampler_equivalence.ofl.layout" ] || layout=(--layout0 "$(cat "$W/sampler_equivalence.ofl.layout")")
    "$R/xshader_gfxtest.exe" "$W/sampler_equivalence.ofl.vs.dxil" "$W/sampler_equivalence.ofl.ps.dxil" \
        "$W/sampler_equivalence.vs.host.dxil" "$W/sampler_equivalence.ps.host.dxil" --srv 3d,2d --targets f,f \
        --samplers volume-linear,aniso-wrap --imm-window "${layout[@]}" \
        --imm "$(cygpath -w "$vertex"),$(cygpath -w "$pixel")"
}
sed 's/00000400 00c00000 18f00000/00010400 08c00000 18f00000/' \
    "$W/sampler_equivalence.ofl.ps.hlsl" > "$N/sampler_aniso_tuning.hlsl"
if cmp -s "$W/sampler_equivalence.ofl.ps.hlsl" "$N/sampler_aniso_tuning.hlsl"; then
    echo 'sampler_aniso_tuning: mutation did not apply'
    exit 1
fi
echo '--- sampler_aniso_tuning (must pass)'
sampler_equivalence "$W/sampler_equivalence.ofl.vs.hlsl" "$N/sampler_aniso_tuning.hlsl" || exit 1
echo '--- sampler_aniso_equiv_off (must be refused)'
if XS_SAMPLER_ANISO_EQUIV=0 sampler_equivalence "$W/sampler_equivalence.ofl.vs.hlsl" "$N/sampler_aniso_tuning.hlsl" \
    > "$N/sampler_aniso_equiv_off.log" 2>&1 ||
   ! grep -Fq 'constant sampler anisotropic API equivalence disabled (XS_SAMPLER_ANISO_EQUIV=0)' "$N/sampler_aniso_equiv_off.log"; then
    exit 1
fi
cat "$N/sampler_aniso_equiv_off.log"
sed 's/00c00000 18500000/00c00000 19500000/' "$W/sampler_equivalence.ofl.vs.hlsl" > "$N/sampler_volume_explicit_z.hlsl"
echo '--- sampler_volume_explicit_z (must be refused)'
if sampler_equivalence "$N/sampler_volume_explicit_z.hlsl" "$N/sampler_aniso_tuning.hlsl" \
    > "$N/sampler_volume_explicit_z.log" 2>&1 ||
   ! grep -Fq 'constant Texture3D sampler uses unproven Z or XY/mip filtering' "$N/sampler_volume_explicit_z.log"; then
    exit 1
fi
cat "$N/sampler_volume_explicit_z.log"
# a 32-lane pixel program (tests/gfx/w32_uselect): the mask select inverted (the other operand chosen)
mutate w32_uselect_inv w32_uselect 's/m1 = scc ? exec : false;/m1 = scc ? false : exec;/' --targets f,f --consts 0,1
# derivatives in a 32-lane pixel program (tests/gfx/w32_deriv): the quad lane index wrong
mutate w32_deriv_lane w32_deriv 's/uint xl_lane = .*/uint xl_lane = 0u;/' --srv 2d --samplers lin --targets f,f
# constant buffers of tables read as dwords (README.md section 0; the bench's dword view of the constants starts 16 bytes past
# 256): an immediate offset one dword off (tests/branch2: scale read as limit), and the table constant buffer indexed
# by a vertex value one float4 off (tests/gfx/cbidx, buffer_load idxen through the descriptor)
cmutate branch2_cb_imm branch2 's/xl_p0_t0\[1u\]/xl_p0_t0[2u]/g'
sed 's/xl_p1_t0\[(\(t[0-9]*\) + 0u) >> 2\]/xl_p1_t0[(\1 + 16u) >> 2]/' $W/cbidx.vs.hlsl > $N/cbidx_rawcb.hlsl
$DXC -nologo -T vs_6_0 -E main -Gis -HV 2021 $N/cbidx_rawcb.hlsl -Fo $N/cbidx_rawcb.dxil >/dev/null && echo "--- cbidx_rawcb" &&
    $R/xshader_gfxtest.exe $N/cbidx_rawcb.dxil $W/cbidx.ps.dxil $W/cbidx.vs.host.dxil $W/cbidx.ps.host.dxil --targets f | grep -v ", 0 channel values differ"
# The stored SCC is 0 or 1. A true all-bits mask fails the comparison with 1,
# and a forced 1 makes a false source observable in the second root input.
result=$(omutate w32_scc_true_mask w32_scc_word 's/vcc_hi = t\d+;/vcc_hi = 0xffffffffu;/' --targets f,f --consts 5,8)
printf '%s\n' "$result"
grep -Fq 'gfxtest: FAIL' <<<"$result" || exit 1
result=$(omutate w32_scc_false_one w32_scc_word 's/vcc_hi = t\d+;/vcc_hi = 1u;/' --targets f,f --consts 4,8)
printf '%s\n' "$result"
grep -Fq 'gfxtest: FAIL' <<<"$result" || exit 1
# Each half of a wave32 mixed data/mask move independently changes visible color.
half=low
for mutation in 's/s20 = s4;/s20 = 0u;/' 's/m21 = m5;/m21 = false;/'; do
    result=$(omutate w32_pair_word_$half w32_pair_word "$mutation" --targets f,f --consts 5,8)
    printf '%s\n' "$result"
    grep -Fq 'gfxtest: FAIL' <<<"$result" || exit 1
    half=high
done
# The low SCC word must compare equal to one, and the independent high-word
# predicate must survive the subsequent vector compare to VCC_LO.
result=$(omutate w32_vcc_scc_word w32_vcc_words 's/vcc_lo = t\d+;/vcc_lo = 0xffffffffu;/' --targets f,f --consts 5,8)
printf '%s\n' "$result"
grep -Fq 'gfxtest: FAIL' <<<"$result" || exit 1
result=$(omutate w32_vcc_high_bit w32_vcc_words 's/m107 = vcc_hi != 0u;/m107 = vcc_hi == 0u;/' --targets f,f --consts 4,8)
printf '%s\n' "$result"
grep -Fq 'gfxtest: FAIL' <<<"$result" || exit 1
# uniform lane masks (tests/gfx/umask, w32_umask; offline: the cook makes the title's s_cselect -1, 0): the mask bit of
# a uniform mask inverted (wave64 and wave32)
omutate umask_bit umask 's/m(\d+) = s\1 != 0u;/m$1 = s$1 == 0u;/g' --targets f,f --consts 5,8
omutate w32_umask_bit w32_umask 's/m(\d+) = s\1 != 0u;/m$1 = s$1 == 0u;/g' --targets f,f --consts 5,8
# v_cndmask_b32 with a negated operand (tests/gfx/umask, the pair): the modifier dropped (translator 13 did that)
mutate umask_cndneg umask 's/ ^ 0x80000000u;/;/' --targets f,f --consts 5,8
# 16-bit loads of a 1D texture in the vertex program (tests/gfx/load1d16): rounded toward zero instead of to nearest
# even; the second half of a register not shifted into the high half
for m in 'rtz:s/= xl_f16_rne(/= xl_f16_rtz(/g' 'halves:s/ << (0x10u \& 31u);/ << (0u \& 31u);/g'; do
  sed "${m#*:}" $W/load1d16.vs.hlsl > $N/load1d16_${m%%:*}.hlsl
  if cmp -s $W/load1d16.vs.hlsl $N/load1d16_${m%%:*}.hlsl; then echo "load1d16_${m%%:*}: mutation did not apply"; continue; fi
  $DXC -nologo -T vs_6_0 -E main -Gis -HV 2021 $N/load1d16_${m%%:*}.hlsl -Fo $N/load1d16_${m%%:*}.dxil >/dev/null && echo "--- load1d16_${m%%:*}" &&
      $R/xshader_gfxtest.exe $N/load1d16_${m%%:*}.dxil $W/load1d16.ps.dxil $W/load1d16.vs.host.dxil $W/load1d16.ps.host.dxil --srv 1d --targets f,f | grep -v ", 0 channel values differ"
done
# numbers in VCC (tests/gfx/umask, w32_umask offline: the cook routes two bit tests through vcc_lo and vcc_hi): the
# number read back as the lane mask VCC instead
omutate umask_vccnum umask 's/scc = vcc_lo != 0u;/scc = vcc;/' --targets f,f --consts 5,8
omutate w32_umask_vccnum w32_umask 's/scc = vcc_lo != 0u;/scc = vcc;/' --targets f,f --consts 5,8
# a typed buffer tested as bits before its float use (tests/typedbits): the sign test made always true (the bit tests
# are lowered and matter; the float4 declaration itself is invisible on this GPU, see the test)
cmutate typedbits_sign typedbits 's/bool (b\d+) = \(int\)0u > \(int\)v4;/bool $1 = true;/' --typed 1 28
# f16 instructions with SDWA selects (tests/sdwa16, the ACO cook): the high words read as low words; the inline constant
# taken as its 32-bit float's low word (0) instead of its f16 value; a result for the high word written into the low
# word. Not visible to the test: the PAD result's other word kept instead of zeroed (the cook overwrites that word next)
cmutate sdwa16_srchi sdwa16.aco 's/(src0_sel:WORD_1 src1_sel:WORD_1\n\s*uint t\d+ = v\d+) >> \(0x10u & 31u\)/$1/'
cmutate sdwa16_const sdwa16.aco 's/= 0x3c00u & 0xffffu;/= 0x3f800000u & 0xffffu;/g'
cmutate sdwa16_dsthi sdwa16.aco 's/uint (t\d+) = (t\d+) << \(0x10u & 31u\);\n(\s*)uint (t\d+) = (v\d+) & 0xffffu;/uint $1 = $2;\n$3uint $4 = $5 & 0xffff0000u;/g'
# one heap index read raw or typed on two paths (tests/heapbuf, the ACO cook): the typed path's element index changed
# (the keying itself cannot make wrong code: a wrong hint is refused at the use)
cmutate heapbuf_elem heapbuf.aco 's/= (xl_hv\d+)\[v1\]\.x;/= $1\[v1 ^ 1u\].x;/' --raw t0,u0 --typed 1 42
# a typed buffer used both as integers and as floats (tests/mixedbuf): the loads converted to float values (what a float
# declaration of an integer view would give) instead of keeping the integers' bits
cmutate mixedbuf_conv mixedbuf 's/: (xl_p0_t1_i\[v\d+\]\.x)\);/: asuint((float)$1));/g' --typed 1 42   # (104: the uint twin's loads)
# half fma (tests/fma16): a plain 32-bit fma rounded to half (translator 17 and before), and the round-to-odd step
# left out; both in the container and in the ACO form (v_pk_fmac_f16)
cmutate fma16_mad fma16 's/asuint\(xl_fma16\(/asuint(mad(/g'
cmutate fma16_noodd fma16 's/u = \(\(asuint\(e\) \^ u\) & 0x80000000u\) != 0u \? u - 1u : u \+ 1u;/u = u;/'
cmutate fma16_mad_aco fma16.aco 's/asuint\(xl_fma16\(/asuint(mad(/g'
# scalar registers spilled into lanes of a vector register (tests/lanespill, tests/gfx/lanespill, w32_lanespill): a
# restore that reads the next slot (the lane number off by one), and every restored lane mask taken as "every lane"
cmutate lanespill_lane lanespill 's/(\n\s*s\d+ = s)(12[89]|1[3-9]\d|[2-9]\d\d);/$1.($2+1).";"/e' --typed 1 42
mutate lanespill_mask lanespill 's/^\(\s*m[0-9]*\) = m\(12[89]\|1[3-9][0-9]\|[2-9][0-9][0-9]\);/\1 = true;/' --targets u,u --srv 2d --samplers point
mutate w32_lanespill_mask w32_lanespill 's/^\(\s*m[0-9]*\) = m\(12[89]\|1[3-9][0-9]\|[2-9][0-9][0-9]\);/\1 = true;/' --targets u,u --srv 2d --samplers point
# image atomics (tests/imgatomic, gputest --tex2d): the title's umin without a returned value done as umax, the compared
# and the new value of a compare-exchange exchanged, and (ACO form) image_atomic_sub done as an add
cmutate imgatomic_minmax imgatomic 's/InterlockedMin\((xl_p1_u1\[uint2\(v\d+, v\d+\)\]), (v\d+)\);/InterlockedMax($1, $2);/' --tex2d
cmutate imgatomic_cmpswap imgatomic 's/InterlockedCompareExchange\((xl_p1_u1\[[^\]]+\]), (v\d+), (v\d+), (t\d+)\)/InterlockedCompareExchange($1, $3, $2, $4)/' --tex2d
cmutate imgatomic_sub_aco imgatomic.aco 's/uint (t\d+) = 0u - (v\d+);/uint $1 = $2;/' --tex2d
# 64-bit image atomics (tests/imgatomic64, gputest --tex2d64): the value's dwords exchanged, the title's umax (no returned
# value) done as umin, the returned old value's dwords exchanged, and (ACO form, a16) y read from the low half, the
# compare-exchange's compared and new values exchanged
cmutate imgatomic64_lohi imgatomic64 's/\(\(uint64_t\)(v\d+) << 32 \| \(uint64_t\)(v\d+)\)/((uint64_t)$2 << 32 | (uint64_t)$1)/g' --tex2d64
cmutate imgatomic64_max imgatomic64.aco 's/if \(exec\) \{ InterlockedMax\(/if (exec) { InterlockedMin(/' --tex2d64
cmutate imgatomic64_old imgatomic64 's/(q\d+)\.x = \(uint\)xl_o; (q\d+)\.y = \(uint\)\(xl_o >> 32\);/$1.y = (uint)xl_o; $2.x = (uint)(xl_o >> 32);/g' --tex2d64
cmutate imgatomic64_a16hi imgatomic64.aco 's/uint (t\d+) = (v\d+) >> \(0x10u & 31u\);\n(\s*)if \(exec\) \{ InterlockedMax/uint $1 = $2 & 0xffffu;\n$3if (exec) { InterlockedMax/' --tex2d64
cmutate imgatomic64_cmpswap imgatomic64.aco 's/InterlockedCompareExchange\((xl_p1_u1\[[^\]]+\]), (\(\(uint64_t\)v\d+ << 32 \| \(uint64_t\)v\d+\)), (\(\(uint64_t\)v\d+ << 32 \| \(uint64_t\)v\d+\)), xl_o\)/InterlockedCompareExchange($1, $3, $2, xl_o)/g' --tex2d64
# buffer sizes read from descriptors (tests/bufdims, gputest --stride 0 80): a structured view's element count taken as
# its bytes / 64, a typed view's count one larger, a raw view's bytes one dword short (ACO form: read through s_lshr)
cmutate bufdims_stride bufdims 's/ = e \/ 20u;/ = e \/ 16u;/g' --stride 0 80 --typed 1 42 --raw u0
cmutate bufdims_typed bufdims 's/\{ (xl_p0_t1)\.GetDimensions\((t\d+)\); \}/{ $1.GetDimensions($2); $2 += 1u; }/g' --stride 0 80 --typed 1 42 --raw u0
cmutate bufdims_raw_aco bufdims.aco 's/(xl_p1_u0\.GetDimensions\(e, st\); t\d+ = min\(e, 0x3fffffffu\) \* 4u);/$1 - 4u;/g' --stride 0 80 --typed 1 42 --raw u0
# 32-bit atomics at 16-bit coordinates (tests/imgatomic16, ACO form): x taken as the whole register
cmutate imgatomic16_a16x imgatomic16.aco 's/uint (t\d+) = (v\d+) & 0xffffu;/uint $1 = $2;/g' --tex2d
# two neighbouring samplers in one 8-dword heap load (tests/gfx/heapsamp2, offline): the second sampler read at the first's index
omutate heapsamp2_second heapsamp2 's/(xl_d\d+) = (xl_d\d+) \+ 0x10u;/$1 = $2;/' --srv 2d --samplers lin,point --targets f,f
# one heap sampler loaded on two paths into one register (tests/gfx/heapjoin, offline, translator 55): the samples after
# the join read the other path's sampler (index variable of the register flipped between heap entries 0 and 1)
heapjoin_result=$(omutate heapjoin_index heapjoin 's/(.*)xl_d8 >> 4/$1(xl_d8 ^ 16u) >> 4/s' --srv 2d,2d --samplers lin,point --targets f,f --consts 0,1) || exit 1
printf '%s\n' "$heapjoin_result"
grep -Eq '[1-9][0-9]* channel values differ' <<<"$heapjoin_result" || exit 1
# immediate sampler words in VCC (tests/gfx/vccsamp, vccsamp32): the word VCC holds read as 0 (what a lane-mask reading
# of the register would have given for the sampler's filter word)
omutate vccsamp_word vccsamp 's/hardware words 00003618 00fff000 18f00000 80000000/hardware words 00003618 00fff000 00000000 80000000/' --srv 2d,r32 --targets f,f \
  --imm "$(cygpath -w $W/vccsamp.ofl.vs.hlsl),$(cygpath -w $N/vccsamp_word.hlsl)"
omutate vccsamp32_word vccsamp32 's/hardware words 00003618 00fff000 18f00000 80000000/hardware words 00003618 00fff000 00000000 80000000/' --srv 2d,r32 --targets f,f \
  --imm "$(cygpath -w $W/vccsamp32.ofl.vs.hlsl),$(cygpath -w $N/vccsamp32_word.hlsl)"
omutate w32_vccsamp_word w32_vccsamp 's/hardware words 00003618 00fff000 18f00000 80000000/hardware words 00003618 00fff000 00000000 80000000/' --srv 2d,r32 --targets f,f \
  --imm "$(cygpath -w $W/w32_vccsamp.ofl.vs.hlsl),$(cygpath -w $N/w32_vccsamp_word.hlsl)"
# descriptors copied into s[104:107] and pairs of a descriptor word and a number (tests/gfx/descpair, offline): the
# number moved with the pair dropped (translator 20's pointer-pair move copied no value), and the load through the words
# built from VCC dropped (what a refusal-free misreading of VCC as a mask would leave)
omutate descpair_data descpair 's/\n\s*s23 = t\d+;//' --targets f,f,f
omutate descpair_vccload descpair 's/s24 = t\d+;/s24 = 0u;/' --targets f,f,f
# the complement of a 64-lane uniform mask (tests/gfx/umask64, offline): its lane bit taken as the other boolean
omutate umask64_not umask64 's/m16 = s16 != 0u;/m16 = s16 == 0u;/' --targets f,f --consts 6,8
# the undefined lane-mask merge (README.md 10.1; tests/gfx/undefmerge, _m1, _m0, offline). P = s[42:43] is written only
# on the narrowing arm; the merge is D = (P & ~EXEC) | (new & EXEC), used as L & D. Must FAIL: the arm's constant read
# as -1 (undef_arm), new value and P exchanged (undef_swap), P taken inside EXEC with the undefined value set to true
# (undef_inexec). Must PASS: the undefined value set to true everywhere (undef_garbage: the theorem, what the windows
# prove, observed on the GPU). Must be REFUSED by the translator: the use without "& L" (undef_nolive: the cook patches
# s_andn2_b64 s[2:3], s[2:3], s[44:45] into s_not_b64 s[2:3], s[44:45], so the undefined bits reach EXEC).
UMOPT="--srv 2d --samplers lin --targets f"
omutate undef_arm undefmerge_m1 's/m42 = s42 != 0u;/m42 = true;/' $UMOPT --consts 1,39
omutate undef_swap undefmerge 's/m40 = m42 && !exec;/m40 = m42 && exec;/; s/m42 = vcc && exec;/m42 = vcc && !exec;/' $UMOPT --consts 2,165
omutate undef_inexec undefmerge 's/m42 = false/m42 = true/; s/m40 = m42 && !exec;/m40 = m42;/' $UMOPT --consts 2,165
opass() {  # name test perl-expression gfx-options: a mutation that must NOT change the picture
  local name=$1 test=$2 expr=$3; shift 3
  perl -0pe "$expr" $W/$test.ofl.ps.hlsl > $N/$name.hlsl
  if cmp -s $W/$test.ofl.ps.hlsl $N/$name.hlsl; then echo "$name: mutation did not apply"; return; fi
  local prof=$(grep -o -m1 'dxc -T ps_6_[0-9]' $W/$test.ofl.ps.hlsl | cut -d' ' -f3)
  $DXC -nologo -T $prof -E main -Gis -HV 2021 $N/$name.hlsl -Fo $N/$name.dxil >/dev/null 2>&1 || { echo "$name: compile failed"; return; }
  echo "--- $name (must pass)"
  $R/xshader_gfxtest.exe $W/$test.ofl.vs.dxil $N/$name.dxil $W/$test.vs.host.dxil $W/$test.ps.host.dxil "$@"
}
opass undef_garbage undefmerge 's/m42 = false/m42 = true/' $UMOPT --consts 2,165
opass undef_garbage_m0 undefmerge_m0 's/m42 = false/m42 = true/' $UMOPT --consts 0,165
orefuse() {  # name test extra-patches: the test's cook with more patches; the translator must refuse the pipeline
  local name=$1 test=$2 extra=$3 dev=C:/gulfstream-work/gdkx-ref/sdk/devpctools
  local cook=$(grep -m1 '^// cook' $TD/gfx/$test.hlsl | cut -d' ' -f3-)
  echo "--- $name (must be refused)"
  (cd $W/cookrun && PATH="$dev:$PATH" ./xshader_cook.exe $(cygpath -w $N/$name.ofl) --vs $(cygpath -w $W/$test.vs.cdxil) --ps $(cygpath -w $W/$test.ps.cdxil) \
     --srv 2d --samplers lin --targets f ${cook},$extra > $N/$name.cook.log 2>&1) || { echo "$name: cook failed"; return; }
  if $R/xshader.exe offline-gfx $N/$name.ofl -o $N/$name.ofl > $N/$name.log 2>&1; then echo "$name: TRANSLATED (must not be)"; else grep -m1 "pipeline not translated" $N/$name.log; fi
}
orefuse undef_nolive undefmerge ps:0xb8:8A822C02:BE82082C
# the same in the 32-lane form (tests/gfx/w32_undefmerge*): P = s42 a 32-bit uniform mask; the use is
# EXEC = L & ~(~D) after s_mov_b32 exec_lo, L (refusal: s_andn2_b32 exec_lo, exec_lo, s40 patched into s_not_b32 exec_lo, s40)
omutate w32_undef_arm w32_undefmerge_m1 's/m42 = s42 != 0u;/m42 = true;/' $UMOPT --consts 1,39
omutate w32_undef_inexec w32_undefmerge 's/m42 = false/m42 = true/; s/m40 = m42 && !exec;/m40 = m42;/' $UMOPT --consts 2,165
opass w32_undef_garbage w32_undefmerge 's/m42 = false/m42 = true/' $UMOPT --consts 2,165
orefuse w32_undef_nolive w32_undefmerge ps:0xbc:8A7E287E:BEFE0728
# The former quad-only and reconstructed-direction references can agree with wrong output.
python -I "$TD/wave_cube_checks.py" "$(cygpath -w "$R")" "$(cygpath -w "$W")" "$(cygpath -w "$N")" "$(cygpath -w "$DXC")" || exit 1
# ---- audit of translator 21 (branch audit8; findings in xl-scratch/audit-shader8/FINDINGS.md) ----
# The title's narrowing arm (tests/gfx/undefskip, offline): P is assigned behind an execz skip and reaches the merge
# undefined on the skip path as well, accepted by the trust of gives_way (no window). Must FAIL: P's constant read as -1
# (undefskip_arm), the "every lane has t" result D = 0 read as -1 (undefskip_allt), the skip edge sent to the merge
# without the restore of EXEC (undefskip_skip: shows that the skip is taken; it is NOT with bits 165, where every quad
# is mixed). Must PASS: the undefined P set to true everywhere (undefskip_garbage).
USOPT="--srv 2d --samplers lin --targets f --consts 1,39"
omutate undefskip_arm undefskip 's/m42 = s42 != 0u;/m42 = true;/' $USOPT
omutate undefskip_allt undefskip 's/m40 = s40 != 0u;/m40 = true;/' $USOPT
omutate undefskip_skip undefskip 's/(s_cbranch_execz label_00AC\n[^\n]*next = )0xacu/${1}0xbcu/' $USOPT
opass undefskip_garbage undefskip 's/m42 = false/m42 = true/' $USOPT
# Sequences translator 21 accepts and must REFUSE (translator 20 refused each one; all print "TRANSLATED (must not be)"
# until the findings are fixed). Each is a patch over the region +0x80.. of undefmerge / w32_undefmerge; s10 = mode,
# s11 = bits (any number), L = s[2:3] / s8. "U" below: a register that is a uniform mask on one path (s_mov -1) and
# the number s11 on the other (mode 2), which the join keeps as a uniform mask whose lane bit m<U> has windows.
# F1 (32 lanes): number-path logic takes U's name as a lane set although U is no uniform mask on the other path:
#   s44 = s11 on one path, never written on the other; s45 = s44 & ~U; scc = s45 != 0; s46 = scc ? s11 : 0;
#   s47 = s46 & U (taken as exact); L &= (s47 == 0 ? -1 : 0). The picture depends on the entry value of s44 (GPU:
#   s44 initialised to 0 or to -1 gives two different pictures).
orefuse audit_numshort w32_undefmerge ps:0x84:BF840008:BF840003,ps:0x88:BF07810A:BEAA03C1,ps:0x8c:BF850005:BEAC030B,ps:0x90:BEAA0380:BF820001,ps:0x94:BE893C6A:BEAA030B,ps:0x98:BF880003:8A2D2A2C,ps:0x9c:7C0204F0:BF07802D,ps:0xa0:BF820001:852E800B,ps:0xa4:BEEA03C1:872F2A2E,ps:0xa8:8A287E2A:BF07802F,ps:0xac:872B7E6A:8530C180,ps:0xb0:88282B28:87083008,ps:0xb4:BEFE0308:BF800000,ps:0xb8:BEA80728:BF800000,ps:0xbc:8A7E287E:BF800000,ps:0xc0:BE88037E:BF800000,ps:0xc4:BF880030:BF800000
# F2 (32 lanes): s_wqm_b32 exec_lo, U reads m<U> (operand kind u: facts_precheck checks the number only)
orefuse audit_wqm32 w32_undefmerge ps:0x84:BF840008:BF840002,ps:0x88:BF07810A:BEAA03C1,ps:0x8c:BF850005:BF820001,ps:0x90:BEAA0380:BEAA030B,ps:0x94:BE893C6A:BEFE092A,ps:0x98:BF880003:877E087E,ps:0x9c:7C0204F0:BEFE097E,ps:0xa0:BF820001:BF800000,ps:0xa4:BEEA03C1:BF800000,ps:0xa8:8A287E2A:BF800000,ps:0xac:872B7E6A:BF800000,ps:0xb0:88282B28:BF800000,ps:0xb4:BEFE0308:BF800000,ps:0xb8:BEA80728:BF800000,ps:0xbc:8A7E287E:BF800000,ps:0xc0:BE88037E:BF800000,ps:0xc4:BF880030:BF800000
# F3 (64 lanes): s[42:43] = 0 on both paths, then s43 = s11 on one: the join keeps the pair a uniform mask without any
#   window (the high dword's flag is taken over); s_or_b64 exec, exec, s[42:43] reads m42
orefuse audit_umask_hi undefmerge ps:0x80:BF07820A:BEAA0480,ps:0x84:BF840008:BF07820A,ps:0x88:BF07810A:BF840001,ps:0x8c:BF850005:BEAB030B,ps:0x90:BEAA0480:88FE2A7E,ps:0x94:BE88246A:BF800000,ps:0x98:BF880003:BF800000,ps:0x9c:7C0204F0:BF800000,ps:0xa0:BF820001:BF800000,ps:0xa4:BEEA04C1:BF800000,ps:0xa8:8AA87E2A:BF800000,ps:0xac:87AA7E6A:BF800000,ps:0xb0:88A82A28:BF800000,ps:0xb4:BEAC0828:BF800000,ps:0xb8:8A822C02:BF800000,ps:0xbc:BEFE0A02:BF800000,ps:0xc0:BF880031:BF800000
# F4 (32 lanes): vcc_hi holds a lane mask; s_and_b32 s44, vcc_hi, U is lowered on the lane path (m107 && m<U>) but its
#   rule reads U's number
orefuse audit_vcchi w32_undefmerge ps:0x80:BF07820A:BEEB0308,ps:0x84:BF840008:BF07820A,ps:0x88:BF07810A:BF840002,ps:0x8c:BF850005:BEAA03C1,ps:0x90:BEAA0380:BF820001,ps:0x94:BE893C6A:BEAA030B,ps:0x98:BF880003:872C2A6B,ps:0x9c:7C0204F0:BE88032C,ps:0xa0:BF820001:BF800000,ps:0xa4:BEEA03C1:BF800000,ps:0xa8:8A287E2A:BF800000,ps:0xac:872B7E6A:BF800000,ps:0xb0:88282B28:BF800000,ps:0xb4:BEFE0308:BF800000,ps:0xb8:BEA80728:BF800000,ps:0xbc:8A7E287E:BF800000,ps:0xc0:BE88037E:BF800000,ps:0xc4:BF880030:BF800000
# F5 (32 lanes): U through a spill slot (v_writelane_b32 v20, U, 0; v_readlane_b32 s44, v20, 0) comes back as a
#   uniform mask without windows; L &= s44
orefuse audit_spill w32_undefmerge ps:0x84:BF840008:BF840002,ps:0x88:BF07810A:BEAA03C1,ps:0x8c:BF850005:BF820001,ps:0x90:BEAA0380:BEAA030B,ps:0x94:BE893C6A:D7610014,ps:0x98:BF880003:0001002A,ps:0x9c:7C0204F0:D760002C,ps:0xa0:BF820001:00010114,ps:0xa4:BEEA03C1:87082C08,ps:0xa8:8A287E2A:BF800000,ps:0xac:872B7E6A:BF800000,ps:0xb0:88282B28:BF800000,ps:0xb4:BEFE0308:BF800000,ps:0xb8:BEA80728:BF800000,ps:0xbc:8A7E287E:BF800000,ps:0xc0:BE88037E:BF800000,ps:0xc4:BF880030:BF800000
# Fixed native fixtures. Require a value mismatch after successful shader compilation and GPU execution.
proof_mismatch() {
  local name=$1 test=$2 ref=$3 groups=$4 expr=$5
  local log="$N/$name.log"
  shift 5
  perl -0pe "$expr" "$W/$test.auto.hlsl" > "$N/$name.hlsl" || exit 1
  if cmp -s "$W/$test.auto.hlsl" "$N/$name.hlsl"; then
    echo "$name: mutation did not apply"
    exit 1
  fi
  "$DXC" -nologo -T "${PROOF_PROFILE:-cs_6_0}" -E main -Gis -HV 2021 "$N/$name.hlsl" -Fo "$N/$name.dxil" || exit 1
  echo "--- $name"
  local rc=0
  "$R/xshader_gputest.exe" "$N/$name.dxil" "$W/$ref.host.dxil" --dispatch "$groups" 1 1 "$@" > "$log" 2>&1 || rc=$?
  cat "$log"
  if [ "$rc" -ne 1 ] || ! grep -qE '^gputest: u[01]: .* [1-9][0-9]* differ' "$log"; then
    echo "$name: expected a GPU output mismatch"
    exit 1
  fi
}
proof_mismatch scc_descriptor_mul scc_proof_lane scc_proof 2 's/(s_mul_i32 s20, s2, 4[^\n]*\n)/$1    scc = false;\n/'
proof_mismatch scc_pointer_or scc_proof_lane scc_proof 2 's/(s_or_b32 s20, s4, 1[^\n]*\n\s*scc = )true;/${1}false;/'
# With exact descriptor bits, the AND computes SCC from the lowered result.
proof_mismatch scc_descriptor_and scc_proof_lane scc_proof 2 's/(s_and_b32 s20, s1, 0[^\n]*\n(?:(?![ \t]*\/\/)[^\n]*\n)*?[ \t]*scc = )(?:false|t\d+ != 0u);/${1}true;/'
proof_mismatch cmp_overlap_64lo cmp_proof_wave cmp_proof 1 's/(v_cmp_gt_u64[^\n]*\n\s*uint t\d+ = )s8;/${1}0u;/'
proof_mismatch cmp_overlap_64hi cmp_proof_wave cmp_proof 1 's/(v_cmp_gt_u64[^\n]*\n\s*uint t\d+ = s8;\n\s*uint t\d+ = )s9;/${1}0u;/'
proof_mismatch cmp_overlap_16 cmp_proof_wave cmp_proof 1 's/(v_cmp_gt_i16[^\n]*\n\s*uint t\d+ = )s21;/${1}0u;/'
proof_mismatch cmp_overlap_sdwa cmp_proof_wave cmp_proof 1 's/(v_cmp_gt_u32[^\n]*\n\s*uint t\d+ = )s20;/${1}0u;/'
proof_mismatch cmp_overlap_class cmp_proof_wave cmp_proof 1 's/(v_cmp_class_f32[^\n]*\n\s*uint t\d+ = )s20;/${1}0u;/'
proof_mismatch cmp_overlap_exec cmp_proof_wave cmp_proof 1 's/(v_cmpx_eq_u64[^\n]*\n\s*uint )(t\d+)( = exec_lo;)([\s\S]*?)(\n\s*for \(uint l = 0u;[^\n]+\n)/$1$2$3$4$5      $2 = exec_lo;\n/'

proof_mismatch global_high global_proof4_lane global_proof4 1 's/d <= xl_va_size/\(uint\)d <= xl_va_size/g' --global-window
proof_mismatch global_tail global_proof4_lane global_proof4 1 's/d <= xl_va_size - 8u/d < xl_va_size/g' --global-window
proof_mismatch global_sign global_proof4_wave global_proof4 1 's/\(uint\)\(\(int\)\(v << 24\) >> 24\)/\(v \& 255u\)/g' --global-window
proof_mismatch global_atomic global_proof4_lane global_proof4 1 's/xl_va\.InterlockedAdd\(\(uint\)d, /xl_va.InterlockedAdd((uint)d, 0u * /g' --global-window
proof_mismatch program_table global_proof4_lane global_proof4 1 's/0xba00089au/0xba00089bu/' --global-directory
proof_mismatch pc_scalar global_proof4_wave global_proof4 1 's/(s28 = )0xba00092du/${1}0xba00092eu/i' --global-directory
proof_mismatch scalar_offset global_proof4_lane global_proof4 1 's/\(s18 & ~3u\)/(0u)/g' --global-directory
proof_mismatch scalar_vcc_offset global_vcc_lane global_proof4 1 's/\(s18 & ~3u\)/(0u)/g' --global-directory
proof_mismatch physical_offset global_proof4_lane global_proof4 1 's/b\.y \+ off - a\.z/b.y + off/g' --global-directory
proof_mismatch raw_sub_add global_proof4_lane global_proof4 1 's/InterlockedAdd\(a\.y, 0u - /InterlockedAdd(a.y, /g' --global-directory
proof_mismatch raw_fmin_direction global_fmin_lane global_fmin 1 's/sk < mk/sk > mk/g' --global-directory
proof_mismatch raw_fmin_nan global_fmin_lane global_fmin 1 's/sa <= 0x7f800000u \&\& ma <= 0x7f800000u \&\& //g' --global-window
proof_mismatch raw_fmin_zero global_fmin_wave global_fmin 1 's/\(sa \| ma\) != 0u \&\& //g' --global-directory
proof_mismatch raw_fmax_nan global_proof4_lane global_proof4 1 's/sa <= 0x7f800000u \&\& ma <= 0x7f800000u \&\& //g' --global-window
proof_mismatch raw_fmax_zero global_proof4_wave global_proof4 1 's/\(sa \| ma\) != 0u \&\& //g' --global-directory
proof_mismatch raw_fmax_prior global_proof4_lane global_proof4 1 's/\.x = prior;/\.x = src;/g' --global-window
proof_mismatch raw_fmax_retry global_proof4_lane global_proof4 1 's/if \(expected == prior\) break;/break;/g' --global-directory
proof_mismatch scalar_span global_proof4_lane global_proof4 1 's/(bool found = xl_span\([^;]*?), 64u, false/$1, 4u, false/g' --global-directory
proof_mismatch pc_scalar_align pc_buffer_lane pc_buffer 4 's/\+ 3u\) >> 2/\+ 0u) >> 2/g'
proof_mismatch pc_scalar_partial pc_buffer_wave pc_buffer 4 's/< 9u \? xl_program0/< 5u ? xl_program0/g'
proof_mismatch pc_vector_byte pc_buffer_lane pc_buffer 4 's/xl_program0\[\(([^\n\[]+) >> 2\) \+ 1u\]/xl_program0[($1 >> 2)]/'
# (translator 74) each dword of a vector load range-checked on its own; the offset sum taken without wrapping
proof_mismatch computed_vector_payload computed_buffer_lane computed_buffer 5 's/if \(o \+ 4u <= xn\)/if (o + 8u <= xn)/g' --global-directory
proof_mismatch computed_vector_carry computed_buffer_wave computed_buffer 5 's/\(uint64_t\)([a-z0-9\[\]]+)( \+ 8u, xn)/$1$2/g' --global-window
# (translator 74) descriptor words read as data: FORMAT, swizzle, index stride, ADD_TID and the per-dword bound each
# taken at run time
proof_mismatch vecbuf_format vecbuf_lane vecbuf 6 's/\(\(xw3 >> 12\) & 0x7fu\) != 0u/true/g' --global-window
PROOF_PROFILE=cs_6_6 proof_mismatch heap_width_mip heap_width heap_width 1 's/GetDimensions\(0u,/GetDimensions(1u,/g' --width-views
PROOF_PROFILE=cs_6_6 proof_mismatch heap_width_wave_mip heap_width_paired heap_width 1 's/GetDimensions\(0u,/GetDimensions(1u,/g' --width-views
PROOF_PROFILE=cs_6_6 proof_mismatch heap_pair_image_slot heap_pair_image_wave heap_pair_image 1 's/xl_d32 = s14 \+ 0u;/xl_d32 = s14 - 64u;/' --sample-t1 --gather-levels 42
PROOF_PROFILE=cs_6_6 proof_mismatch heap_swap_image_value heap_swap_image heap_swap_image 1 's/s12 = s24;/s12 = 0u;/' --sample-t1 --gather-levels 42
proof_mismatch mask_swap_drop mask_swap_lane mask_swap_lane 1 's/m21 = b1;/m21 = false;/'
proof_mismatch empty_join_orn empty_join_wave empty_join 2 's/s93 \| t0;/s93 | 0u;/'
proof_mismatch empty_join_nand_invert empty_join_nand empty_join 2 's/uint t1 = ~t0;/uint t1 = t0;/'
proof_mismatch swept_vcc_cmp swept_vcc swept_vcc 2 's/0u < v0;/2u < v0;/'
proof_mismatch vcc_pair_alias vcc_pair32 vcc_pair32 1 's/vcc_hi = (t\d+);/vcc_hi = vcc_lo;/'
proof_mismatch vcc_pair_stale_high vcc_pair32 vcc_pair32 1 's/^([ \t]*)s23 = t\d+;\r?$/$1\/\/ Keep the old high dword./m'
proof_mismatch predicate_pair_stale_high predicate_pair32 predicate_pair32 1 's/^([ \t]*)m37 = m49;\r?$/$1\/\/ Keep the old predicate./m'
proof_mismatch d16_fixed_high d16_fixed_offset d16_uint_view 1 's/(uint t\d+ = v2) & 0xffffu;/$1 >> 16u;/' --typed-uav 0 57
proof_mismatch vecbuf_swizzle vecbuf_wave vecbuf 6 's/bool xsw = \(xw1 >> 31\) != 0u/bool xsw = false/g' --global-directory
proof_mismatch vecbuf_index_stride vecbuf_lane vecbuf 6 's/8u << \(\(xw3 >> 21\) & 3u\)/8u/g' --global-directory
proof_mismatch vecbuf_add_tid vecbuf_wave vecbuf 6 's/\(\(xw3 >> 23\) & 1u\) != 0u \? (t\d+) % xis : 0u/0u/g' --global-window
proof_mismatch vecbuf_whole_payload vecbuf_lane vecbuf 6 's/if \(o \+ 4u <= xn\)/if (xo + 16u <= xn)/g' --global-directory
proof_mismatch vecbuf_fast_bound vecbuf_wave vecbuf 6 's/if \(!xsw && xo \+ (\d+)u <= xn\)/if (!xsw)/g' --global-window
proof_mismatch computed_scalar_prefix computed_buffer_wave computed_buffer 5 's/bytes > 12u/bytes > 16u/g; s/bytes > 4u/bytes > 8u/g' --global-directory
# Root views past their run (translator 132, tests/rootfar.hlsl, bench.cmd: the offline form; xshader_gputest --root-far):
# every read through the host root view (the room ignored), the title address without its high dword, no bound at
# 0xfffffffc (row 3 of the directory lies there), the memo reused for an address before its base (d wraps).
proof_mismatch rootfar_room rootfar.aco rootfar 1 's/b <= xl_rf0_room - 4u/b <= 0xfffffff8u/g' --root-far
proof_mismatch rootfar_addr_hi rootfar.aco rootfar 1 's/\(\(uint64_t\)xl_rf0_hi\) << 32/0ull/g' --root-far
proof_mismatch rootfar_bound rootfar.aco rootfar 1 's/if \(o > 0xfffffffbull\) return 0u;//g' --root-far
proof_mismatch rootfar_memo rootfar.aco rootfar 1 's/xl_rfm\.z < 4u \|\| d > \(uint64_t\)\(xl_rfm\.z - 4u\)/d + 4u > xl_rfm.z/g' --root-far

# The per-lane forms of the wave model (README.md 11.14): each mutation of a paired or hybrid translation must give a
# GPU output mismatch. None of them can hang: the skeleton's barriers stay where they are (G1-G4), a removed barrier
# leaves none to wait at, and the bounded extra round leaves its loop at the next generation. The two mutations that
# could hang (a g-loop left on the wave's own condition; a tag never turned back into its offset) are not run.
form_mismatch() {  # name test model perl-expression [gputest options]
  local name=$1 test=$2 model=$3 expr=$4
  local log="$N/$name.log"
  shift 4
  perl -0pe "$expr" "$W/$test.$model.hlsl" > "$N/$name.hlsl" || exit 1
  if cmp -s "$W/$test.$model.hlsl" "$N/$name.hlsl"; then
    echo "$name: mutation did not apply"
    exit 1
  fi
  local prof=$(grep -o -m1 'dxc -T cs_6_[0-9]' "$N/$name.hlsl" | cut -d' ' -f3)
  "$DXC" -nologo -T ${prof:-cs_6_0} -E main -Gis -HV 2021 "$N/$name.hlsl" -Fo "$N/$name.dxil" >/dev/null || exit 1
  local groups=$(grep -m1 '^// dispatch' "$TD/$test.hlsl" | cut -d' ' -f3)
  echo "--- $name"
  local rc=0
  "$R/xshader_gputest.exe" "$N/$name.dxil" "$W/$test.host.dxil" --dispatch "${groups:-64}" 1 1 "$@" > "$log" 2>&1 || rc=$?
  grep -v adapter "$log"
  if [ "$rc" -ne 1 ] || ! grep -qE '^gputest: u[01]: .* [1-9][0-9]* differ' "$log"; then
    echo "$name: expected a GPU output mismatch"
    exit 1
  fi
}
# a wrong lane map: paired wave64 takes the other half; paired wave32 puts console lane l on the host lane of l ^ 1 (the
# hybrid has no lane map to get wrong: any numbering of its threads is a relabelling, which is why it is portable)
form_mismatch pl_lanemap64 hy_reduce64 paired 's/\? y : x; \}/? x : y; }/'
form_mismatch pl_lanemap32 hy_reduce_w32 paired 's/xl_l0 = xl_tid\.x & 31u;/xl_l0 = (xl_tid.x & 31u) ^ 1u;/'
# a ballot gathered from the wrong bit; ballots left out (a wave-wide test on the lane's own bit)
form_mismatch pl_ballot hy_reduce64 paired 's/WaveActiveBallot\(\(\((\w+) >> xl_l0\)/WaveActiveBallot(((\1 >> (xl_l0 ^ 1u))/'
form_mismatch pl_ownbit hy_reduce64 paired 's/\n\s*\w+ = WaveActiveBallot\([^\n]*//g'
# a missing barrier: one exchange collected in its publishing phase; every barrier gone (no barrier, no hang)
form_mismatch hy_nosync hy_reduce64 hybrid 's/((?:XL_SYNC[\s\S]*?){4})\n\s*XL_SYNC\n/$1\n/'
form_mismatch hy_nobarrier hy_reduce256 hybrid 's/GroupMemoryBarrierWithGroupSync\(\); xl_g\+\+;/xl_g++;/'
form_mismatch hy_noorder hy_order64 hybrid 's/GroupMemoryBarrierWithGroupSync\(\); xl_g\+\+;/xl_g++;/'
# a wrong slot; waves sharing slots; the accumulator never cleared; ghost lanes in EXEC; readfirstlane always lane 0
form_mismatch hy_slot hy_reduce64 hybrid 's/XL_V\(xl_g - 1u, /XL_V(xl_g - 1u, 1u + /'
form_mismatch hy_wave0 hy_reduce256 hybrid 's/(#define XL_V\(g, i\) xl_xv\[\(\(\(g\) & 1u\) \* \d+u \+ )xl_w\)/${1}0u)/'
form_mismatch hy_noclear hy_reduce64 hybrid 's/if \(xl_lead\) \{ XL_M\(xl_g \+ 1u, 0u\) = 0u; XL_M\(xl_g \+ 1u, 1u\) = 0u; \} //'
form_mismatch hy_ghost hy_reduce48 hybrid 's/uint xl_count = min\([^;]*;/uint xl_count = 64u;/'
form_mismatch pl_ghost hy_reduce48 paired 's/uint xl_count = min\([^;]*;/uint xl_count = 64u;/'
form_mismatch hy_first0 hy_reduce64 hybrid 's/\(xl_first\(exec_lo, exec_hi\)\) & 63u/(0u) & 63u/'
# an extra round (a wave that fell out of a g-loop's bottom leaves only on even generations): NOT RUN. It is not bounded:
# when a round of the g-loop holds an even number of XL_SYNCs, a wave that reaches the bottom on an odd generation does
# so every round and the group never leaves (hy_loops256 at translator 62: eight per round of the inner g-loop; one
# nvlddmkm 153 on 2026-12-02). It never gave a mismatch either (README.md 11.15: hy_loops cannot see it; open).
# form_mismatch hy_extra hy_loops256 hybrid 's/if \(next < (0x[0-9a-f]+u)\) next = \1;  \/\/ fell out/if (next < $1 && (xl_g & 1u) == 0u) next = $1;  \/\/ fell out/g'

# f16 transcendentals (the one documented approximation, CONTRIBUTING.md; bench.cmd's tests\f16): only the core value may be the
# host's. Everything around it is exact, so each of these mutations of a translation must FAIL xshader_f16test (all 65,536
# inputs against the correctly rounded reference, special values bit for bit, rcp / sqrt / rsq exact).
fmutate() {  # name test perl-expression [f16test options]
  local name=$1 test=$2 expr=$3; shift 3
  perl -0pe "$expr" "$W/$test.hlsl" > "$N/$name.hlsl"
  if cmp -s "$W/$test.hlsl" "$N/$name.hlsl"; then echo "$name: mutation did not apply"; return; fi
  "$DXC" -nologo -T cs_6_0 -E main -Gis -HV 2021 "$N/$name.hlsl" -Fo "$N/$name.dxil" >/dev/null 2>&1 || { echo "$name: compile failed"; return; }
  echo "--- $name"
  "$R/xshader_f16test.exe" "$N/$name.dxil" --quiet --exact rcp,sqrt,rsq "$@" | grep -E '^f16test: (PASS|FAIL)'
}
fmutate f16_nan_quiet f16_plain.aco.auto 's/return h \| 0x0200u;/return h;/'
fmutate f16_rcp_zero_sign f16_plain.auto 's/fn == 0u \|\| fn == 2u \? \(s \| 0x7c00u\)/fn == 0u || fn == 2u ? 0x7c00u/'
fmutate f16_sqrt_neg_zero f16_plain.aco.auto 's/fn == 1u \? h :/fn == 1u ? 0u :/'
fmutate f16_log_zero f16_plain.auto 's/fn == 3u \? 0xfc00u/fn == 3u ? 0xfe00u/'
fmutate f16_exp_neg_inf f16_plain.aco.wave 's/fn == 4u \? \(s != 0u \? 0u : 0x7c00u\)/fn == 4u ? (s != 0u ? 0x8000u : 0x7c00u)/'
fmutate f16_rsq_inf f16_plain.auto 's/fn == 2u \? 0u : 0x7c00u/fn == 2u ? 0x7c00u : 0x7c00u/'
fmutate f16_invalid_nan f16_plain.wave 's/return 0xfe00u;/return 0x7e00u;/'
fmutate f16_rcp_neg f16_plain.aco.auto 's/\| \(fn == 0u \? s : 0u\)/| 0u/'
fmutate f16_denormal_in f16_plain.aco.auto 's/asfloat\(0x33800000u\)/asfloat(0x34000000u)/'
fmutate f16_keep_high f16_plain.aco.auto 's/(uint t\d+ = v\d+) & 0xffff0000u;/$1 \& 0u;/'
fmutate f16_pad_high f16_pad.aco.auto 's/(v_rcp_f16 v2, v0 dst_sel:WORD_0[^\n]*\n[^\n]*\n[^\n]*\n\s*if \(exec\) \{ v2 = )(t\d+);/$1$2 | 0x10000u;/' --split
fmutate f16_neg_drop f16_neg.aco.auto 's/(uint t\d+ = t\d+) \^ 0x8000u;/$1;/' --pre neg
fmutate f16_abs_drop f16_abs.auto 's/(uint t\d+ = t\d+) & 0x7fffu;/$1;/' --pre abs
fmutate f16_src_word1 f16_neg.aco.auto 's/uint (t\d+) = (v\d+) >> \(0x10u & 31u\);/uint $1 = $2;/' --pre neg

# ---- translator 54 (branch images): cube level / level-0 sampling, v_cube* in the wave model, gather texel offsets,
# d16 loads and stores of 3D images and 2D arrays. Every mutation must make the GPU comparison FAIL (exit 1 otherwise).
# img_mismatch <name> <translation (file in $W without .hlsl)> <reference test> <groups> <perl> [gputest options]
img_mismatch() {
  local name=$1 file=$2 ref=$3 groups=$4 expr=$5
  shift 5
  perl -0pe "$expr" "$W/$file.hlsl" > "$N/$name.hlsl" || exit 1
  if cmp -s "$W/$file.hlsl" "$N/$name.hlsl"; then echo "$name: mutation did not apply"; exit 1; fi
  local prof=$(grep -o -m1 'dxc -T cs_6_[0-9]' "$N/$name.hlsl" | cut -d' ' -f3)
  "$DXC" -nologo -T ${prof:-cs_6_0} -E main -Gis -HV 2021 "$N/$name.hlsl" -Fo "$N/$name.dxil" >/dev/null || { echo "$name: compile failed"; exit 1; }
  local extra=()
  case " $* " in *" --sample-t1 "*|*" --cube-t1 "*) extra=(--sampler-source "$N/$name.hlsl");; esac
  echo "--- $name"
  local rc=0
  "$R/xshader_gputest.exe" "$N/$name.dxil" "$W/$ref.host.dxil" --dispatch "$groups" 1 1 "$@" "${extra[@]}" > "$N/$name.log" 2>&1 || rc=$?
  grep -v adapter "$N/$name.log"
  if [ "$rc" -ne 1 ] || ! grep -qE '^gputest: u[01]: .* [1-9][0-9]* differ' "$N/$name.log"; then echo "$name: expected a GPU output mismatch"; exit 1; fi
}
# gfx_mismatch <name> <test> <pair|ofl|ofl-vs|proof> <perl> <gfx options>
gfx_mismatch() {
  local name=$1 test=$2 kind=$3 expr=$4
  shift 4
  local src=$W/$test.ps.hlsl vs=$W/$test.vs.dxil layout=()
  if [[ "$kind" = ofl* ]]; then
    src=$W/$test.ofl.ps.hlsl vs=$W/$test.ofl.vs.dxil
    [ -s "$W/$test.ofl.layout" ] && layout=(--layout0 "$(cat "$W/$test.ofl.layout")")
  fi
  local stage=ps ps=$N/$name.dxil
  local host_vs=$W/$test.vs.host.dxil host_ps=$W/$test.ps.host.dxil
  if [ "$kind" = proof ] || [ "$kind" = interp ]; then
    src=$W/$test.auto.hlsl vs=$W/guarded_mrt.vs.dxil
    [ "$kind" = interp ] && vs=$W/$test.vs.dxil
    host_vs=$vs host_ps=$W/$test.host.dxil
  fi
  if [ "$kind" = mesh-proof ]; then
    stage=ms src=$W/$test.auto.hlsl vs=$N/$name.dxil ps=$W/$test.ps.dxil
    host_vs=$W/$test.host.dxil host_ps=$ps
  fi
  if [ "$kind" = ofl-vs ]; then
    stage=vs src=$W/$test.ofl.vs.hlsl vs=$N/$name.dxil ps=$W/$test.ofl.ps.dxil
  fi
  perl -0pe "$expr" "$src" > "$N/$name.hlsl" || exit 1
  if cmp -s "$src" "$N/$name.hlsl"; then echo "$name: mutation did not apply"; exit 1; fi
  local prof=$(grep -o -m1 "dxc -T ${stage}_6_[0-9]" "$src" | cut -d' ' -f3)
  "$DXC" -nologo -T "${prof:-${stage}_6_6}" -E main -Gis -HV 2021 "$N/$name.hlsl" -Fo "$N/$name.dxil" >/dev/null 2>&1 || { echo "$name: compile failed"; exit 1; }
  echo "--- $name"
  local rc=0
  "$R/xshader_gfxtest.exe" "$vs" "$ps" "$host_vs" "$host_ps" "$@" "${layout[@]}" > "$N/$name.log" 2>&1 || rc=$?
  grep -E "differ|FAIL|PASS" "$N/$name.log" | grep -v ", 0 channel values differ"
  if [ "$rc" -ne 1 ] || ! grep -Eq ', [1-9][0-9]* channel values differ|, [1-9][0-9]* counter columns differ' "$N/$name.log"; then echo "$name: expected a picture mismatch"; exit 1; fi
}
gfx_mismatch pixel_pair_stale_direct pixel_pair32 proof 's/^([ \t]*)s55 = s93;\r?$/$1\/\/ Keep the old high dword./m' --targets f --consts 1
gfx_mismatch pixel_pair_stale_restore pixel_pair32 proof 's/^([ \t]*)s99 = s93;\r?$/$1\/\/ Keep the old saved high dword./m' --targets f --consts 1
gfx_mismatch sdwa_entry_low sdwa_entry proof 's/v28 = 0x3800u;/v28 = 0x3c00u;/' --targets f --consts 0
gfx_mismatch interp_mask_value interp_taint interp 's/v4 = 0x3f800000u;/v4 = 0u;/' --targets f --consts 0
  gfx_mismatch sdwa_conversion_wrong_half sdwa_conversion proof 's/uint t6 = v39 >> \(0x10u & 31u\);/uint t6 = v39;/' --targets f --consts 1
  gfx_mismatch sdwa_conversion_wrong_class sdwa_conversion proof 's/uint t8 = v39 >> \(0x10u & 31u\);/uint t8 = v39;/' --targets f --consts 1
  gfx_mismatch sdwa_mesh_wrong_half sdwa_conversion_mesh mesh-proof 's/uint t11 = v39 >> \(0x10u & 31u\);/uint t11 = v39;/' --targets f --consts 1 --mesh 1
  gfx_mismatch orphan_mesh_missing_mask mesh_orphan_number mesh-proof 's/m12 = b2;/m12 = false;/' --targets f --consts 0 --mesh 1
  gfx_mismatch orphan_mesh_missing_number mesh_orphan_number mesh-proof 's/s40 = t5;/s40 = 0u;/' --targets f --consts 0 --mesh 1
  gfx_mismatch guarded_ms_primitive mesh_guarded_primitive mesh-proof 's/v3 = m40 \? v25 : v24;/v3 = v24;/' --targets f --consts 0 --mesh 1
  gfx_mismatch guarded_ms_color mesh_guarded_primitive mesh-proof 's/v2 = vcc \? v3 : 0u;/v2 = 0u;/' --targets f --consts 0 --mesh 1
  gfx_mismatch guarded_ms_stale_join mesh_guarded_number_join mesh-proof 's/v2 = m10 \? v3 : 0u;/v2 = v3;/' --targets f --consts 2 --mesh 1
  gfx_mismatch guarded_ms_wrong_and mesh_guarded_number_join mesh-proof 's/v3 = 0xffffffffu & v26;/v3 = v24;/' --targets f --consts 0 --mesh 1
  gfx_mismatch pixel_logic_spill_restore pixel_logic_spill proof 's/m40 = m131;/m40 = false;/' --targets f
  gfx_mismatch pixel_logic_spill_or pixel_logic_spill proof 's/m44 = m44 \|\| m46;/m44 = m44;/' --targets f
  gfx_mismatch pixel_perm_missing_mask pixel_perm_high proof 's/m12 = b1;/m12 = false;/' --targets f
  gfx_mismatch pixel_perm_missing_number pixel_perm_low proof 's/s41 = t0;/s41 = 0u;/' --targets f
  gfx_mismatch pixel_exec_spill_restore pixel_exec_spill proof 's/m40 = m131;/m40 = m40;/' --targets f --consts 0
  gfx_mismatch pixel_exec_spill_quad_restore pixel_exec_spill_quad proof 's/m40 = m131;/m40 = m40;/' --targets f --consts 0
  gfx_mismatch pixel_nested_first_restore pixel_read_spills proof 's/m40 = m131;/m40 = m40;/' --targets f --consts 0
  gfx_mismatch pixel_nested_second_restore pixel_read_spills proof 's/m42 = m133;/m42 = m42;/' --targets f --consts 0
  gfx_mismatch pixel_reverse_first_restore pixel_reverse_spills proof 's/m40 = m131;/m40 = m40;/' --targets f --consts 0
  gfx_mismatch pixel_reverse_second_restore pixel_reverse_spills proof 's/m42 = m133;/m42 = m42;/' --targets f --consts 0
  gfx_mismatch pixel_reverse_quad_first_restore pixel_reverse_spills_quad proof 's/m40 = m131;/m40 = m40;/' --targets f --consts 0
  gfx_mismatch pixel_reverse_quad_second_restore pixel_reverse_spills_quad proof 's/m42 = m133;/m42 = m42;/' --targets f --consts 0
  gfx_mismatch pixel_guard_loop_count pixel_guard_loop proof 's/s10 = 2u;/s10 = 1u;/' --targets f --consts 1
  gfx_mismatch pixel_guard_loop_value pixel_guard_loop proof 's/s40 = 0x3f800000u;/s40 = 0u;/' --targets f --consts 0
  gfx_mismatch pixel_spill_restore pixel_spill_gap proof 's/m40 = m131;/m40 = m40;/' --targets f --consts 0
gfx_mismatch dead_mask_pair_high dead_mask_pair_guard proof 's/v4 = s71;/v4 = 0u;/' --targets f --consts 0
gfx_mismatch dpp_guard_stale_compare dpp_guard_taint proof 's/v5 = vcc \? 0x3f800000u : 0u;/v5 = 0u;/' --targets f --consts 1
gfx_mismatch dead_byte0_wrong dead_byte0 proof 's/v19 = asuint\(\(float\)t1\);/v19 = 0u;/' --targets f --consts 0
gfx_mismatch dead_byte1_wrong dead_byte1 proof 's/v19 = asuint\(\(float\)t1\);/v19 = 0u;/' --targets f --consts 1
gfx_mismatch dead_pair_missing_low dead_mixed_pair proof 's/v19 = t6;/v19 = 0u;/' --targets f --consts 0
gfx_mismatch dead_pair_missing_high dead_mixed_pair proof 's/v19 = t13;/v19 = t11;/' --targets f --consts 1
gfx_mismatch dead_window_dropped_write dead_vector_window proof 's/v19 = 0x3e800000u;/v19 = 0u;/' --targets f --consts 0
gfx_mismatch dead_interp_dropped_write dead_interp_window interp 's/v19 = xl_in.r1.x;/v19 = 0u;/' --targets f --consts 0
gfx_mismatch dead_dpp_overwrite dead_alu_window7 proof 's/v19 = asuint\(asfloat\(v3\) - asfloat\(t\d+\)\);/v19 = 0x3f800000u;/' --targets f --consts 0
gfx_mismatch isolated_second_value isolated_read proof 's/s40 = 0x40000000u;/s40 = 0u;/' --targets f --consts 1
gfx_mismatch depth_write_drop depth_early_write ofl 's/\[earlydepthstencil\]//' --depth-counter write
gfx_mismatch depth_read_drop depth_early_read ofl 's/\[earlydepthstencil\]//' --depth-counter read
gfx_mismatch depth_stencil_drop depth_early_stencil ofl 's/\[earlydepthstencil\]//' --depth-counter stencil
gfx_mismatch depth_less_reversed depth_less ofl 's/SV_DepthLessEqual/SV_DepthGreaterEqual/' --depth-compare less
gfx_mismatch depth_greater_reversed depth_greater ofl 's/SV_DepthGreaterEqual/SV_DepthLessEqual/' --depth-compare greater
python -I "$TD/pixel_depth.py" negative "$(cygpath -w "$R/xshader.exe")" "$(cygpath -w "$W")" "$(cygpath -w "$N")" || exit 1
CUBEOPT="--srv cube,cubea --samplers lin,point,pml --targets f,f,f,f"
gfx_mismatch instance_double_start instance_buffer_add ofl-vs 's/(v3 = xl_in\.e\d+);/$1 + 7u;/' --targets u --instances 4,7
gfx_mismatch volume_base_slice volume_point_clamp ofl 's/(SampleLevel\(xl_ss0, float3\(asfloat\(v\d+\), asfloat\(v\d+\), )asfloat\(v\d+\)/${1}0.0/g' \
  --srv 3dmips --targets f,f --samplers point --imm-window \
  --imm "$(cygpath -w "$W/volume_point_clamp.ofl.ps.hlsl")"
gfx_mismatch volume_linear_instead volume_point_clamp ofl 's/00c00000 14000000/00c00000 14500000/' \
  --srv 3dmips --targets f,f --samplers point --imm-window \
  --imm "$(cygpath -w "$W/volume_point_clamp.ofl.vs.hlsl"),$(cygpath -w "$N/volume_linear_instead.hlsl")"
# The static test signature can instantiate an intentionally wrong border state.
gfx_mismatch volume_border_instead volume_point_clamp ofl 's/00000092 00c00000 14000000/000001b6 00c00000 14000000/' \
  --srv 3dmips --targets f,f --samplers point \
  --imm "$(cygpath -w "$W/volume_point_clamp.ofl.vs.hlsl"),$(cygpath -w "$N/volume_border_instead.hlsl")"
echo '--- volume_point_explicit_z (must be refused)'
sed 's/00c00000 14000000/00c00000 15000000/' "$W/volume_point_clamp.ofl.ps.hlsl" > "$N/volume_point_explicit_z.hlsl"
if "$R/xshader_gfxtest.exe" "$W/volume_point_clamp.ofl.vs.dxil" "$W/volume_point_clamp.ofl.ps.dxil" \
    "$W/volume_point_clamp.vs.host.dxil" "$W/volume_point_clamp.ps.host.dxil" --srv 3dmips --targets f,f \
    --samplers point --imm-window --imm "$(cygpath -w "$N/volume_point_explicit_z.hlsl")" \
    > "$N/volume_point_explicit_z.log" 2>&1 ||
   ! grep -Fq 'constant Texture3D sampler uses unproven Z or XY/mip filtering' "$N/volume_point_explicit_z.log"; then exit 1; fi
cat "$N/volume_point_explicit_z.log"
# Cube sampling: the host direction's S from u (s = 2u - 3) replaced by u - 1.5; u and v exchanged; +Y's T inverted;
# in the pixel stage (container pair, offline, wave32), in compute (lane model, forced wave model, ACO cook).
gfx_mismatch cube_scale cube pair 's/return xl_cubevec\(u \* 2\.0 - 3\.0,/return xl_cubevec(u - 1.5,/' $CUBEOPT
gfx_mismatch cube_swap cube ofl 's/xl_cubevec\(u \* 2\.0 - 3\.0, v \* 2\.0 - 3\.0,/xl_cubevec(v * 2.0 - 3.0, u * 2.0 - 3.0,/' $CUBEOPT
gfx_mismatch cube_face cube pair 's/f == 2u \? float3\(s, m, t\)/f == 2u ? float3(s, m, -t)/' $CUBEOPT
gfx_mismatch w32_cube_face w32_cube ofl 's/f == 2u \? float3\(s, m, t\)/f == 2u ? float3(s, m, -t)/' $CUBEOPT
img_mismatch cubecs_scale cubecs.auto cubecs 16 's/return xl_cubevec\(u \* 2\.0 - 3\.0,/return xl_cubevec(u - 1.5,/' --cube-t1 --raw u0
img_mismatch cubecs_face_wave cubecs.wave cubecs 16 's/f == 4u \? float3\(s, -t, m\)/f == 4u ? float3(-s, -t, m)/' --cube-t1 --raw u0
img_mismatch cubecs_sc_aco cubecs.aco.wave cubecs 16 's/\(x < 0\.0 \? z : -z\)/(x < 0.0 ? -z : z)/' --cube-t1 --raw u0
# v_cube* as data (tests/cubealu): the tie order (z must win ties), the sign test of -0, the factor 2 of ma; lane model,
# wave model and the ACO cook. (Sampling cannot see the tie order: at a tie the face coordinate lies on the shared edge.)
img_mismatch cubealu_tie cubealu.auto cubealu 64 's/abs\(z\) >= abs\(x\) && abs\(z\) >= abs\(y\)/abs(z) > abs(x) \&\& abs(z) > abs(y)/' --raw u0
img_mismatch cubealu_tie_wave cubealu.wave cubealu 64 's/abs\(y\) >= abs\(x\)/abs(y) > abs(x)/' --raw u0
img_mismatch cubealu_negzero cubealu.aco.auto cubealu 64 's/\(v < 0\.0 \? 1u : 0u\)/(asuint(v) >> 31)/' --raw u0
img_mismatch cubealu_ma cubealu.aco.wave cubealu 64 's/return 2\.0 \* \(a == 2u/return (a == 2u/' --raw u0
# Gather texel offsets: dropped, X and Y exchanged, Y read from the wrong field ([11:6] instead of [13:8]). (Not
# sign-extending the six bits cannot fail: the host honours only an offset's low six bits, as the console does; measured.)
img_mismatch gatheroff_none gatheroff.auto gatheroff 64 's/, int2\(\(int\)\((\w+) << 26u\) >> 26, \(int\)\(\1 << 18u\) >> 26\)\)/)/g' --sample-t1
img_mismatch gatheroff_xy gatheroff.wave gatheroff 64 's/int2\(\(int\)\(([\w\[\]]+) << 26u\) >> 26, \(int\)\(\1 << 18u\) >> 26\)/int2((int)($1 << 18u) >> 26, (int)($1 << 26u) >> 26)/g' --sample-t1
img_mismatch gatheroff_yfield gatheroff.aco.auto gatheroff 64 's/(int2\(\(int\)\((\w+) << 26u\) >> 26, \(int\)\(\2) << 18u\) >> 26\)/$1 << 20u) >> 26)/g' --sample-t1
# gathers at a level (translator 109, tests/gatherlevel*): the level, the sampler's bias, the footprint rule (the D3D
# reference arithmetic and another project's float floor instead of the host unit's 21-bit cut, rounding down at 8
# bits), a NaN coordinate, the border value, Gather's texel order, the offsets and the channel each must change the output
img_mismatch gatherlevel_level_up gatherlevel.auto gatherlevel 64 's/uint xl_glv = min\(\(uint\)xl_gl,/uint xl_glv = min((uint)xl_gl + 1u,/g' --sample-t1 --gather-levels 41
img_mismatch gatherlevel_level_zero gatherlevel.aco.auto gatherlevel 64 's/uint xl_glv = min\(\(uint\)xl_gl,/uint xl_glv = min(0u,/g' --sample-t1 --gather-levels 41
img_mismatch gatherlevel_bias gatherlevel.auto gatherlevel 64 's/min\(4\.0, (asfloat\(\w+\)) \+ 1\.0\)\)/min(4.0, $1 + 0.0))/g' --sample-t1 --gather-levels 41
img_mismatch gatherlevel_rule_d3d gatherlevel.auto gatherlevel 64 's/const int64_t q = [^\n]*\n(\s*)return \(int\)\(\(q - 128\) >> 8\);/precise float s = c * (float)size; precise float t = s - 0.5;\n$1return (int)round(t * 256.0) >> 8;/' --sample-t1 --gather-levels 41
img_mismatch gatherlevel_rule_floor gatherlevel.wave gatherlevel 64 's/const int64_t q = [^\n]*\n(\s*)return \(int\)\(\(q - 128\) >> 8\);/$1return (int)floor(c * (float)size - 0.5);/' --sample-t1 --gather-levels 41
img_mismatch gatherlevel_round_down gatherlevel.auto gatherlevel 64 's/\+ 4096\) >> 13;/) >> 13;/' --sample-t1 --gather-levels 41
img_mismatch gatherlevel_nan gatherlevel.paired gatherlevel 64 's/isnan\(u\) \? 0\.0 :/isnan(u) ? 0.5 :/' --sample-t1 --gather-levels 41
img_mismatch gatherlevel_border gatherlevel_unorm.auto gatherlevel_unorm 64 's/if \(any\(xl_go\)\) xl_gr = select\([^;]*;//g' --sample-t1 --gather-levels 28
img_mismatch gatherlevel_order gatherlevel_rg16.auto gatherlevel_rg16 64 's/\{ xl_g0 \+ int2\(0, 1\), xl_g0 \+ int2\(1, 1\),/{ xl_g0 + int2(1, 1), xl_g0 + int2(0, 1),/g' --sample-t1 --gather-levels 34
img_mismatch gatherlevel_offset gatherlevel.hybrid gatherlevel 64 's/\) \+ int2\(\(int\)\(/) + 0 * int2((int)(/g' --sample-t1 --gather-levels 41
img_mismatch gatherlevel_channel gatherlevel_unorm.aco.auto gatherlevel_unorm 64 's/\.Load\(int3\(p, xl_glv\)\)\.w;/.Load(int3(p, xl_glv)).z;/g' --sample-t1 --gather-levels 28
# d16 stores and loads of 3D images and 2D arrays: a store's high half taken unshifted; a load's two halves exchanged.
img_mismatch imgd16a_store_high imgd16a.auto imgd16a 32 's/(image_store[^\n]*\n(?:[^\n]*\n)*?\s*uint t\d+ = v\d+) >> \(0x10u & 31u\);/$1;/' --tex2da16
img_mismatch imgd16c_store_high imgd16c.aco.wave imgd16c 32 's/(image_store[^\n]*\n(?:[^\n]*\n)*?\s*uint t\d+ = v\d+(?:\[l\])?) >> \(0x10u & 31u\);/$1;/' --tex3d16
img_mismatch imgd16v_load_half imgd16v.wave imgd16v 32 's/(image_load[^\n]*\n(?:[^\n]*\n)*?[^\n]*)xl_f16_rne\(/$1 0u * xl_f16_rne(/' --tex3d16r
echo "translator 54 mutations: all failed as they must"
# Channel classes (translator 60, tests/chanclass_*). This GPU returns the view's own bits through either declaration
# (as tests/typedbits notes), so a wrong declaration itself cannot change the output here; what the bench can see is
# which arm runs. Each arm is marked (its bits XOR 1): the float arm on the UNORM view (lane model) and on the R32_FLOAT
# view (the ACO cook, wave model), the uint4 twin on the UINT view (wave model) must each change the output; so the
# constant the device module sets picks the float declaration for float views and the twin for integer views.
img_mismatch chanclass_f_float_arm chanclass_f.auto chanclass_f 64 's/asuint\((xl_p0_t1\.Load\(int3\([^)]*\)\)\.[xyzw])\)/(asuint($1) ^ 1u)/g' --tex-t1 28
img_mismatch chanclass_d_float_arm chanclass_d.aco.wave chanclass_d 64 's/asuint\((xl_p0_t1\.Load\(int3\([^)]*\)\)\.[xyzw])\)/(asuint($1) ^ 1u)/g' --tex-t1 41
img_mismatch chanclass_u_twin_arm chanclass_u.wave chanclass_u 64 's/(xl_p0_t1_i\.Load\(int3\([^)]*\)\)\.[xyzw])\)/($1 ^ 1u))/g' --tex-t1 30
echo "translator 60 mutations: all failed as they must"

# Mark the selected declaration without ever issuing a mismatched host access.
img_mismatch viewtype_store_float_arm viewtype_store.auto viewtype_store 64 's/(xl_p0_u1\[uint2\([^)]*\)\] = )asfloat\(.*?;/$1 0.5f;/' --tex2d-format 28 --raw t0,u0
img_mismatch viewtype_uint_integer_arm viewtype_uint.auto viewtype_uint 64 's/(xl_p0_t0_i\.Load\(int3\([^)]*\)\)\.x)\)/($1 ^ 0x3f800000u))/' --tex-t1 42
img_mismatch viewtype_depth_float_arm viewtype_depth.auto viewtype_depth 64 's/asuint\((xl_p0_t0\.Load\(int3\([^)]*\)\)\.x)\)/(asuint($1) ^ 1u)/' --tex-t1 21

# ---- translator 62: DPP8 without fi reads 0 from an inactive source lane (bench.cmd dpp8_proof, README.md 11.17).
# Each mutation fetches the inactive lane's value instead (the fi:1 reading): the GPU comparison must FAIL, in the wave
# model and in both per-lane forms, wave64 and wave32.
for t in dpp8_proof64_wave dpp8_proof64_paired dpp8_proof64_hybrid dpp8_proof32_wave dpp8_proof32_hybrid; do
  img_mismatch "${t}_fetch" "$t.auto" "${t%_*}" 1 's/= (b\d+(?:_[01])?) \? (t\d+(?:_[01])?) : 0u;/= $2;/g'
done
echo "translator 62 mutations: all failed as they must"

$DXC -nologo -T cs_6_0 -E clamp_u32 -D XLP_NO_CLAMP=1 "$TD/gpu_proofs.hlsli" -Fo "$N/clamp_u32_wrap.dxil" || exit 1
if $R/xshader_gputest.exe "$W/clamp_u32.dxil" "$N/clamp_u32_wrap.dxil" --dispatch 1 1 1; then
  echo "unsigned NC modulo-wrap control unexpectedly matched"; exit 1
fi
$DXC -nologo -T cs_6_0 -E lds_append_proof -D XLP_APPEND_ONE=1 "$TD/gpu_proofs.hlsli" -Fo "$N/lds_append_one.dxil" || exit 1
if $R/xshader_gputest.exe "$W/lds_append_paired.dxil" "$N/lds_append_one.dxil" --dispatch 1 1 1; then
  echo "DS_APPEND incorrect population control unexpectedly matched"; exit 1
fi
$DXC -nologo -T cs_6_0 -E copied_exclusion -D XLP_WRONG_EXCLUSION=1 "$TD/gpu_proofs.hlsli" -Fo "$N/copied_exclusion_wrong.dxil" || exit 1
if $R/xshader_gputest.exe "$W/copied_exclusion.dxil" "$N/copied_exclusion_wrong.dxil" --dispatch 2 1 1; then
  echo "wrong saved exclusion unexpectedly matched"; exit 1
fi
if $R/xshader_gputest.exe "$W/local_vcc_exclusion.dxil" "$W/copied_exclusion.host.dxil" --dispatch 2 1 1; then
  echo "partial VCC inactive lane control unexpectedly matched"; exit 1
fi
$DXC -nologo -T cs_6_0 -E vcc_table_ref -D XLP_WRONG_VCC_TABLE=1 "$TD/gpu_proofs.hlsli" -Fo "$N/vcc_table_wrong.dxil" || exit 1
if $R/xshader_gputest.exe "$W/vcc_table_single_wave.dxil" "$N/vcc_table_wrong.dxil" --dispatch 1 1 1; then
  echo "wrong VCC table fixture unexpectedly matched"; exit 1
fi
$DXC -nologo -T cs_6_0 -E pc_scalar_table -D XLP_PC_WRONG_RECORD=1 "$TD/gpu_proofs.hlsli" -Fo "$N/pc_scalar_wrong.dxil" || exit 1
if $R/xshader_gputest.exe "$W/pc_scalar_table.dxil" "$N/pc_scalar_wrong.dxil" --dispatch 4 1 1; then
  echo "wrong scalar PC record unexpectedly matched"; exit 1
fi
$DXC -nologo -T cs_6_0 -E main -Gis -HV 2021 -D XL_WRONG_WATERFALL=1 "$TD/min_waterfall.hlsli" -Fo "$N/min_waterfall_wrong.dxil" || exit 1
if $R/xshader_gputest.exe "$W/min_waterfall.dxil" "$N/min_waterfall_wrong.dxil" --dispatch 1 1 1 --min-waterfall-input; then
    echo "minimum-index scheduler wrong threshold unexpectedly matched"; exit 1
else echo "OK: minimum-index scheduler wrong threshold detected"; fi
$DXC -nologo -T cs_6_0 -E mask_permutation -D XLP_WRONG_MASK_HALF=1 "$TD/gpu_proofs.hlsli" -Fo "$N/mask_permutation_wrong.dxil" || exit 1
if $R/xshader_gputest.exe "$W/mask_permutation.dxil" "$N/mask_permutation_wrong.dxil" --dispatch 1 1 1; then
  echo "wrong mask-half permutation unexpectedly matched"; exit 1
fi
$DXC -nologo -T cs_6_0 -E mask_numeric_or -D XLP_WRONG_NUMERIC_MASK=1 "$TD/gpu_proofs.hlsli" -Fo "$N/mask_numeric_or_wrong.dxil" || exit 1
if $R/xshader_gputest.exe "$W/mask_numeric_or.dxil" "$N/mask_numeric_or_wrong.dxil" --dispatch 2 1 1; then
  echo "wrong numeric mask high word unexpectedly matched"; exit 1
fi
if $R/xshader_gputest.exe "$W/mask_spill_gap_both.dxil" "$N/mask_permutation_wrong.dxil" --dispatch 1 1 1; then
  echo "interleaved spill wrong mask half unexpectedly matched"; exit 1
fi
for test in mask_xor_pair_opaque mask_spill_gap_vcc mask_copy_only; do
  rc=0
  $R/xshader_gputest.exe "$W/$test.dxil" "$N/mask_permutation_wrong.dxil" --dispatch 1 1 1 > "$N/$test-wrong.log" 2>&1 || rc=$?
  cat "$N/$test-wrong.log"
  if [ "$rc" -ne 1 ] || ! grep -qE '^gputest: u0: .* [1-9][0-9]* differ' "$N/$test-wrong.log"; then
    echo "$test: expected a wrong native mask result"; exit 1
  fi
done
$DXC -nologo -T cs_6_0 -E loop_accumulator_changed_outer "$TD/gpu_proofs.hlsli" -Fo "$N/loop_accumulator_changed_outer.dxil" || exit 1
if $R/xshader_gputest.exe "$W/loop_accumulator_restore.dxil" "$N/loop_accumulator_changed_outer.dxil" --dispatch 2 1 1; then
  echo "changed outer mask unexpectedly matched"; exit 1
fi
# FP16 DPP: a self fetch instead of the required partner changes the
# rounded result. Compare the proven translation to the deliberately
# wrong independent oracle; it must be rejected by the GPU comparator.
$DXC -nologo -T cs_6_0 -E dpp_half_proof -D XLP_DPP_SELF=1 -D XLP_W=64u "$TD/gpu_proofs.hlsli" -Fo "$N/dpp_half_self.dxil" || exit 1
if $R/xshader_gputest.exe "$W/dpp_half_proof64_paired.dxil" "$N/dpp_half_self.dxil" --dispatch 1 1 1; then
  echo "FP16 DPP self-fetch control unexpectedly matched"; exit 1
fi

$DXC -nologo -T ps_6_0 -E snorm_export -Gis -D XLP_SNORM_UNSIGNED=1 "$TD/guarded_mrt.hlsli" -Fo "$N/snorm_export_unsigned.dxil" || exit 1
if $R/xshader_gfxtest.exe "$W/guarded_mrt.vs.dxil" "$W/snorm_export.dxil" "$W/guarded_mrt.vs.dxil" "$N/snorm_export_unsigned.dxil" --targets f --consts 0x4000c000; then
  echo "SNORM16 unsigned control unexpectedly matched"; exit 1
fi

$DXC -nologo -T ps_6_6 -E sdwa_tail_reference -D XLP_WRONG_SDWA_TAIL=1 "$TD/guarded_mrt.hlsli" -Fo "$N/sdwa_tail_wrong.dxil" || exit 1
if $R/xshader_gfxtest.exe "$W/guarded_mrt.vs.dxil" "$W/sdwa_tail.dxil" "$W/guarded_mrt.vs.dxil" "$N/sdwa_tail_wrong.dxil" --targets f --consts 0; then
  echo "wrong SDWA preserved half unexpectedly matched"; exit 1
fi

$DXC -nologo -T ps_6_6 -E dead_vector_pair -D XLP_WRONG_DEAD_VECTOR=1 "$TD/guarded_mrt.hlsli" -Fo "$N/dead_vector_pair_wrong.dxil" || exit 1
if $R/xshader_gfxtest.exe "$W/guarded_mrt.vs.dxil" "$W/dead_vector_pair.dxil" "$W/guarded_mrt.vs.dxil" "$N/dead_vector_pair_wrong.dxil" --targets f --consts 1; then
  echo "wrong rejected-vector mask unexpectedly matched"; exit 1
fi

$DXC -nologo -T cs_6_0 -E numeric_spill_high -D XLP_WRONG_NUMERIC_SPILL=1 "$TD/gpu_proofs.hlsli" -Fo "$N/numeric_spill_wrong.dxil" || exit 1
if $R/xshader_gputest.exe "$W/numeric_spill_high.dxil" "$N/numeric_spill_wrong.dxil" --dispatch 2 1 1; then
  echo "wrong numeric spill high word unexpectedly matched"; exit 1
fi
$DXC -nologo -T cs_6_0 -E pc_vcc_table -D XLP_WRONG_PC_VCC=1 "$TD/gpu_proofs.hlsli" -Fo "$N/pc_vcc_wrong.dxil" || exit 1
if $R/xshader_gputest.exe "$W/pc_vcc_table.dxil" "$N/pc_vcc_wrong.dxil" --dispatch 1 1 1; then
  echo "wrong PC VCC table record unexpectedly matched"; exit 1
fi
$DXC -nologo -T ps_6_6 -E dead_sample_reference -D XLP_WRONG_DEAD_SAMPLE=1 "$TD/guarded_mrt.hlsli" -Fo "$N/dead_sample_wrong.dxil" || exit 1
if $R/xshader_gfxtest.exe "$W/dead_sample.vs.dxil" "$W/dead_sample.dxil" "$W/dead_sample.vs.dxil" "$N/dead_sample_wrong.dxil" --targets f --srv 2d --samplers point --consts 0; then
  echo "wrong full sample value unexpectedly matched"; exit 1
fi

$DXC -nologo -T ps_6_6 -E ps -D XL_WRONG_D16=1 -Gis -HV 2021 "$TD/pixel_d16_uint.hlsli" -Fo "$N/pixel_d16_wrong.dxil" || exit 1
if $R/xshader_gfxtest.exe "$W/pixel_d16_uint.vs.dxil" "$W/pixel_d16_uint.dxil" "$W/pixel_d16_uint.vs.dxil" "$N/pixel_d16_wrong.dxil" --targets f --d16-buffer rgba16; then
  echo "wrong packed pixel d16 half unexpectedly matched"; exit 1
fi

python -I "$TD/single_wave.py" negative "$W" "$N" || exit 1
