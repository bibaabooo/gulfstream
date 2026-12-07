// own test program (translator 132, src\shader\README.md "Root views past their run (132)"): a root SRV read past the
// bytes its bind resolved. The translation (option 2: a compute program stands for the graphics stages) reads inside the
// room through the host root view and past it through the directory (xshader_gputest --root-far: the room is 40 bytes,
// buffer A's bytes after it are foreign, the next title page lies in two rows of two homes, the rest has no row). The
// host side computes what the console reads: title dword k holds pattern(k), unmapped pages read 0, and a dword past
// NUM_RECORDS (4 GiB - 1) reads 0. Negative controls in negative.sh (rootfar_room, rootfar_addr_hi, rootfar_bound,
// rootfar_memo).
// The SDK's native compile of this test builds the root view's descriptor with the stride bit set in its address word
// (s_bitset1 on word 1) and OOB_SELECT 1: the translator keeps that form on the direct path (reason "address words
// edited"), and its direct reads would run 4 GiB past the bench's buffer; bench.cmd runs only the offline (ACO) form,
// the title's form (NUM_RECORDS -1, OOB_SELECT 3, the address words as bound), and xshader_gputest --root-far refuses a
// translation that does not route.
// Only additions in the addresses: in an earlier version the offline translation read the rows addressed `c - x` at
// `x - c` (the native compile has v_sub / s_sub there, the offline listing v_add of -c and s_lshl2_add): an open
// question of the offline path, outside this test (src\shader\README.md "Root views past their run (132)").
// dispatch 1 1 1
// gpu --root-far
#define RS "SRV(t0), DescriptorTable(UAV(u0, numDescriptors=2))"
ByteAddressBuffer R : register(t0);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
#ifdef XL_HOST
uint pattern(uint word) { return 0x8183f71du ^ (word * 2654435761u); }
// the console's dword at byte o of the view (o on 4 bytes): the run and the next page are mapped, the rest is not
uint title(uint o) { return o > 0xfffffffbu ? 0u : o < 40u + 0x10000u ? pattern(o >> 2) : 0u; }
#define LOAD(o) title(o)
#define LOAD2(o) uint2(title(o), title((o) + 4u))
#define LOAD4(o) uint4(title(o), title((o) + 4u), title((o) + 8u), title((o) + 12u))
#else
#define LOAD(o) R.Load(o)
#define LOAD2(o) R.Load2(o)
#define LOAD4(o) R.Load4(o)
#endif
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint l : SV_GroupIndex, uint3 group : SV_GroupID)
{
    O[0 * 64 + l] = LOAD(l * 4u);                  // dwords 0-9 in the run, 10-63 in the next page (row 1)
    uint2 x2 = LOAD2(24u + l * 8u);                // dwordx2 across the edge (dwords 8 and 9 | 10 and 11 at lane 2)
    O[1 * 64 + l] = x2.x;
    O[2 * 64 + l] = x2.y;
    O[3 * 64 + l] = LOAD(l * 4u + 8u);             // the instruction's offset:8
    uint4 h = LOAD4(l * 16u);                      // header dwords across the edge
    O[4 * 64 + l] = h.x;
    O[5 * 64 + l] = h.y;
    O[6 * 64 + l] = h.z;
    O[7 * 64 + l] = h.w;
    // the memo: the first dword of row 2, then the dword before it (row 1, another home); the second address depends
    // on the first value so that the order stays
    uint a = LOAD(0x8028u + l * 4u);
    O[8 * 64 + l] = a;
    O[9 * 64 + l] = LOAD(0x8024u + l * 4u + (a == 0x12345u ? 4u : 0u));
    O[10 * 64 + l] = LOAD(0x10028u + l * 4u);      // the page after: no row (0)
    // past NUM_RECORDS (0): row 3 lies there in the directory. z is 0 (an output's word before the run is not 0x12345)
    // but not known to the compiler, so the address stays a register
    const uint z = O[4095] == 0x12345u ? 4u : 0u;
    O[11 * 64 + l] = LOAD(0xfffffffcu + z);
    O[12 * 64 + l] = LOAD(0x10020u + (l & 1u) * 4u);   // the page's last two dwords (row 2)
    P[l] = l + group.x;
}
