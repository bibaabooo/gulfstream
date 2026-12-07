// own graphics test: the complement of a 64-lane uniform mask (`s_not_b64 s[16:17], s[14:15]` of an `s_cselect_b64 -1, 0`
// result) is a uniform mask too, a number and a lane mask, and is then ORed with a compare result (the title's
// `s_not_b64 s[10:11], s[10:11]` ... `s_orn2_b64 s[10:11], vcc, s[10:11]`: 48 pipelines were refused at the mask logic
// that follows, because translator 20 made the complement a plain number). umask.hlsl with the cook's patches and one
// more: +0x80 `s_and_b64 s[16:17], s[14:15], s[4:5]` (u0 && u1) becomes `s_not_b64 s[16:17], s[14:15]` (!u0), so that
// the third value of SV_Target1 is (!u0 || v3) (XL_HOST). Offline only: the pair runs the unpatched code.
// offline only
// cook patch=ps:0x34:858E807E:858E80C1,ps:0x5c:8584807E:858480C1,ps:0x64:8586807E:858680C1,ps:0x7c:8588807E:858880C1,ps:0x20:8700830A:876A830A,ps:0x2c:BF078000:BF07806A,ps:0x40:87008C0B:876B8C0B,ps:0x48:BF078000:BF07806B,ps:0x80:8790040E:BE90080E
// gfx --targets f,f --consts 6,8
#define UMASK_NOT64 1
#include "umask.hlsl"
