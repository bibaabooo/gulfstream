// own graphics test: umask.hlsl compiled as a 32-lane pixel program
// console -D__XBOX_ENABLE_WAVE32=1
// offline: the cook turns the four s_cselect exec, 0 of the SDK compiler into the title's s_cselect -1, 0 (the same
// bits in every active lane), so that the offline translation takes them as uniform masks; and the first two bit tests
// of the root constants go through vcc_lo and vcc_hi (written and read as numbers before the first compare writes VCC:
// the title's compiler parks numbers in VCC so)
// cook patch=ps:0x34:8505807E:850580C1,ps:0x5c:8502807E:850280C1,ps:0x64:8503807E:850380C1,ps:0x7c:8504807E:850480C1,ps:0x20:8700830A:876A830A,ps:0x2c:BF078000:BF07806A,ps:0x40:87008C0B:876B8C0B,ps:0x48:BF078000:BF07806B
// gfx --targets f,f --consts 5,8
#include "umask.hlsl"
