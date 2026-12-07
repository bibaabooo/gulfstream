// pcache_test: one tiny compute program; the test makes many host pipelines of it under root signatures that differ.
RWByteAddressBuffer o : register(u0);
[numthreads(64, 1, 1)] void cs(uint i : SV_DispatchThreadID) { o.Store(i * 4, i * 3 + 1); }
