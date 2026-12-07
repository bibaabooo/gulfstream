// A wave32 pair holds the second root bit test in its low word and the
// first predicate in its high word. Both destinations feed the MRT outputs.
// console -D__XBOX_ENABLE_WAVE32=1
// cook patch=ps:0x18:BFA00003:87048C0B,ps:0x40:87008C0B:BE940404,ps:0x48:BF078000:BF078014,ps:0x80:87070205:87070215,ps:0x8c:87010501:87011501
// gfx --targets f,f --consts 5,8
#include "umask.hlsl"
