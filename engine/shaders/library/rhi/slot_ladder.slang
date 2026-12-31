// The slots profile's sampling ladders: case n returns P A[n - 1] S, every other ordinal is white (manual 07, "Texture slots").
#ifndef JAGE_SLOT_UNIT
#if JAGE_SLOT_SEPARATE
// WGSL takes no array of textures: unit k is the texture A##k and the sampler A##k##S of their own
#define JAGE_SLOT_UNIT(A, k) A##_unit(A##k, A##k##S)
#else
#define JAGE_SLOT_UNIT(A, k) A[k]
#endif
#endif
#define JAGE_SLOT_CASES_0(A, P, S)
#define JAGE_SLOT_CASES_1(A, P, S) case 1u: return P JAGE_SLOT_UNIT(A, 0) S;
#define JAGE_SLOT_CASES_2(A, P, S) JAGE_SLOT_CASES_1(A, P, S) case 2u: return P JAGE_SLOT_UNIT(A, 1) S;
#define JAGE_SLOT_CASES_3(A, P, S) JAGE_SLOT_CASES_2(A, P, S) case 3u: return P JAGE_SLOT_UNIT(A, 2) S;
#define JAGE_SLOT_CASES_4(A, P, S) JAGE_SLOT_CASES_3(A, P, S) case 4u: return P JAGE_SLOT_UNIT(A, 3) S;
#define JAGE_SLOT_CASES_5(A, P, S) JAGE_SLOT_CASES_4(A, P, S) case 5u: return P JAGE_SLOT_UNIT(A, 4) S;
#define JAGE_SLOT_CASES_6(A, P, S) JAGE_SLOT_CASES_5(A, P, S) case 6u: return P JAGE_SLOT_UNIT(A, 5) S;
#define JAGE_SLOT_CASES_7(A, P, S) JAGE_SLOT_CASES_6(A, P, S) case 7u: return P JAGE_SLOT_UNIT(A, 6) S;
#define JAGE_SLOT_CASES_8(A, P, S) JAGE_SLOT_CASES_7(A, P, S) case 8u: return P JAGE_SLOT_UNIT(A, 7) S;
#define JAGE_SLOT_CASES_9(A, P, S) JAGE_SLOT_CASES_8(A, P, S) case 9u: return P JAGE_SLOT_UNIT(A, 8) S;
#define JAGE_SLOT_CASES_10(A, P, S) JAGE_SLOT_CASES_9(A, P, S) case 10u: return P JAGE_SLOT_UNIT(A, 9) S;
#define JAGE_SLOT_CASES_11(A, P, S) JAGE_SLOT_CASES_10(A, P, S) case 11u: return P JAGE_SLOT_UNIT(A, 10) S;
#define JAGE_SLOT_CASES_12(A, P, S) JAGE_SLOT_CASES_11(A, P, S) case 12u: return P JAGE_SLOT_UNIT(A, 11) S;
#define JAGE_SLOT_CASES_13(A, P, S) JAGE_SLOT_CASES_12(A, P, S) case 13u: return P JAGE_SLOT_UNIT(A, 12) S;
#define JAGE_SLOT_CASES_14(A, P, S) JAGE_SLOT_CASES_13(A, P, S) case 14u: return P JAGE_SLOT_UNIT(A, 13) S;
#define JAGE_SLOT_CASES_N(A, N, P, S) JAGE_SLOT_CASES_##N(A, P, S)
#define JAGE_SLOT_CASES(A, N, P, S) JAGE_SLOT_CASES_N(A, N, P, S)
// the statement form: case n calls A[n - 1] S and breaks
#define JAGE_SLOT_CALLS_0(A, S)
#define JAGE_SLOT_CALLS_1(A, S) case 1u: JAGE_SLOT_UNIT(A, 0) S; break;
#define JAGE_SLOT_CALLS_2(A, S) JAGE_SLOT_CALLS_1(A, S) case 2u: JAGE_SLOT_UNIT(A, 1) S; break;
#define JAGE_SLOT_CALLS_3(A, S) JAGE_SLOT_CALLS_2(A, S) case 3u: JAGE_SLOT_UNIT(A, 2) S; break;
#define JAGE_SLOT_CALLS_4(A, S) JAGE_SLOT_CALLS_3(A, S) case 4u: JAGE_SLOT_UNIT(A, 3) S; break;
#define JAGE_SLOT_CALLS_5(A, S) JAGE_SLOT_CALLS_4(A, S) case 5u: JAGE_SLOT_UNIT(A, 4) S; break;
#define JAGE_SLOT_CALLS_6(A, S) JAGE_SLOT_CALLS_5(A, S) case 6u: JAGE_SLOT_UNIT(A, 5) S; break;
#define JAGE_SLOT_CALLS_7(A, S) JAGE_SLOT_CALLS_6(A, S) case 7u: JAGE_SLOT_UNIT(A, 6) S; break;
#define JAGE_SLOT_CALLS_8(A, S) JAGE_SLOT_CALLS_7(A, S) case 8u: JAGE_SLOT_UNIT(A, 7) S; break;
#define JAGE_SLOT_CALLS_9(A, S) JAGE_SLOT_CALLS_8(A, S) case 9u: JAGE_SLOT_UNIT(A, 8) S; break;
#define JAGE_SLOT_CALLS_10(A, S) JAGE_SLOT_CALLS_9(A, S) case 10u: JAGE_SLOT_UNIT(A, 9) S; break;
#define JAGE_SLOT_CALLS_11(A, S) JAGE_SLOT_CALLS_10(A, S) case 11u: JAGE_SLOT_UNIT(A, 10) S; break;
#define JAGE_SLOT_CALLS_12(A, S) JAGE_SLOT_CALLS_11(A, S) case 12u: JAGE_SLOT_UNIT(A, 11) S; break;
#define JAGE_SLOT_CALLS_13(A, S) JAGE_SLOT_CALLS_12(A, S) case 13u: JAGE_SLOT_UNIT(A, 12) S; break;
#define JAGE_SLOT_CALLS_14(A, S) JAGE_SLOT_CALLS_13(A, S) case 14u: JAGE_SLOT_UNIT(A, 13) S; break;
#define JAGE_SLOT_CALLS_N(A, N, S) JAGE_SLOT_CALLS_##N(A, S)
#define JAGE_SLOT_CALLS(A, N, S) JAGE_SLOT_CALLS_N(A, N, S)
// WGSL's form, an if chain: a software adapter's loop analysis reaches each merge first from its own unit (manual 07, "Texture slots")
#define JAGE_SLOT_IFS_1(A, P, S) if (jage_v == 1u) jage_r = P JAGE_SLOT_UNIT(A, 0) S;
#define JAGE_SLOT_IFCALLS_1(A, S) if (jage_v == 1u) { JAGE_SLOT_UNIT(A, 0) S; }
#define JAGE_SLOT_IFS_2(A, P, S) JAGE_SLOT_IFS_1(A, P, S) else if (jage_v == 2u) jage_r = P JAGE_SLOT_UNIT(A, 1) S;
#define JAGE_SLOT_IFCALLS_2(A, S) JAGE_SLOT_IFCALLS_1(A, S) else if (jage_v == 2u) { JAGE_SLOT_UNIT(A, 1) S; }
#define JAGE_SLOT_IFS_3(A, P, S) JAGE_SLOT_IFS_2(A, P, S) else if (jage_v == 3u) jage_r = P JAGE_SLOT_UNIT(A, 2) S;
#define JAGE_SLOT_IFCALLS_3(A, S) JAGE_SLOT_IFCALLS_2(A, S) else if (jage_v == 3u) { JAGE_SLOT_UNIT(A, 2) S; }
#define JAGE_SLOT_IFS_4(A, P, S) JAGE_SLOT_IFS_3(A, P, S) else if (jage_v == 4u) jage_r = P JAGE_SLOT_UNIT(A, 3) S;
#define JAGE_SLOT_IFCALLS_4(A, S) JAGE_SLOT_IFCALLS_3(A, S) else if (jage_v == 4u) { JAGE_SLOT_UNIT(A, 3) S; }
#define JAGE_SLOT_IFS_5(A, P, S) JAGE_SLOT_IFS_4(A, P, S) else if (jage_v == 5u) jage_r = P JAGE_SLOT_UNIT(A, 4) S;
#define JAGE_SLOT_IFCALLS_5(A, S) JAGE_SLOT_IFCALLS_4(A, S) else if (jage_v == 5u) { JAGE_SLOT_UNIT(A, 4) S; }
#define JAGE_SLOT_IFS_6(A, P, S) JAGE_SLOT_IFS_5(A, P, S) else if (jage_v == 6u) jage_r = P JAGE_SLOT_UNIT(A, 5) S;
#define JAGE_SLOT_IFCALLS_6(A, S) JAGE_SLOT_IFCALLS_5(A, S) else if (jage_v == 6u) { JAGE_SLOT_UNIT(A, 5) S; }
#define JAGE_SLOT_IFS_7(A, P, S) JAGE_SLOT_IFS_6(A, P, S) else if (jage_v == 7u) jage_r = P JAGE_SLOT_UNIT(A, 6) S;
#define JAGE_SLOT_IFCALLS_7(A, S) JAGE_SLOT_IFCALLS_6(A, S) else if (jage_v == 7u) { JAGE_SLOT_UNIT(A, 6) S; }
#define JAGE_SLOT_IFS_8(A, P, S) JAGE_SLOT_IFS_7(A, P, S) else if (jage_v == 8u) jage_r = P JAGE_SLOT_UNIT(A, 7) S;
#define JAGE_SLOT_IFCALLS_8(A, S) JAGE_SLOT_IFCALLS_7(A, S) else if (jage_v == 8u) { JAGE_SLOT_UNIT(A, 7) S; }
#define JAGE_SLOT_IFS_9(A, P, S) JAGE_SLOT_IFS_8(A, P, S) else if (jage_v == 9u) jage_r = P JAGE_SLOT_UNIT(A, 8) S;
#define JAGE_SLOT_IFCALLS_9(A, S) JAGE_SLOT_IFCALLS_8(A, S) else if (jage_v == 9u) { JAGE_SLOT_UNIT(A, 8) S; }
#define JAGE_SLOT_IFS_10(A, P, S) JAGE_SLOT_IFS_9(A, P, S) else if (jage_v == 10u) jage_r = P JAGE_SLOT_UNIT(A, 9) S;
#define JAGE_SLOT_IFCALLS_10(A, S) JAGE_SLOT_IFCALLS_9(A, S) else if (jage_v == 10u) { JAGE_SLOT_UNIT(A, 9) S; }
#define JAGE_SLOT_IFS_11(A, P, S) JAGE_SLOT_IFS_10(A, P, S) else if (jage_v == 11u) jage_r = P JAGE_SLOT_UNIT(A, 10) S;
#define JAGE_SLOT_IFCALLS_11(A, S) JAGE_SLOT_IFCALLS_10(A, S) else if (jage_v == 11u) { JAGE_SLOT_UNIT(A, 10) S; }
#define JAGE_SLOT_IFS_12(A, P, S) JAGE_SLOT_IFS_11(A, P, S) else if (jage_v == 12u) jage_r = P JAGE_SLOT_UNIT(A, 11) S;
#define JAGE_SLOT_IFCALLS_12(A, S) JAGE_SLOT_IFCALLS_11(A, S) else if (jage_v == 12u) { JAGE_SLOT_UNIT(A, 11) S; }
#define JAGE_SLOT_IFS_13(A, P, S) JAGE_SLOT_IFS_12(A, P, S) else if (jage_v == 13u) jage_r = P JAGE_SLOT_UNIT(A, 12) S;
#define JAGE_SLOT_IFCALLS_13(A, S) JAGE_SLOT_IFCALLS_12(A, S) else if (jage_v == 13u) { JAGE_SLOT_UNIT(A, 12) S; }
#define JAGE_SLOT_IFS_14(A, P, S) JAGE_SLOT_IFS_13(A, P, S) else if (jage_v == 14u) jage_r = P JAGE_SLOT_UNIT(A, 13) S;
#define JAGE_SLOT_IFCALLS_14(A, S) JAGE_SLOT_IFCALLS_13(A, S) else if (jage_v == 14u) { JAGE_SLOT_UNIT(A, 13) S; }
#define JAGE_SLOT_IFS_N(A, N, P, S) JAGE_SLOT_IFS_##N(A, P, S)
#define JAGE_SLOT_IFS(A, N, P, S) JAGE_SLOT_IFS_N(A, N, P, S)
#define JAGE_SLOT_IFCALLS_N(A, N, S) JAGE_SLOT_IFCALLS_##N(A, S)
#define JAGE_SLOT_IFCALLS(A, N, S) JAGE_SLOT_IFCALLS_N(A, N, S)
// ordinal v of array A with N units: P unit S, else WHITE; the indexed form reads A[v - 1] behind a bound test, the ladder switches
#if JAGE_SLOT_INDEXED
#define JAGE_SLOT_LADDER(A, N, v, P, S, WHITE) { const uint jage_o = (v) - 1u; if (jage_o < uint(N)) return P A[jage_o] S; } return WHITE;
#define JAGE_SLOT_CALL(A, N, v, S) { const uint jage_o = (v) - 1u; if (jage_o < uint(N)) A[jage_o] S; }
#elif JAGE_SLOT_SEPARATE
#define JAGE_SLOT_LADDER(A, N, v, P, S, WHITE) { const uint jage_v = (v); var jage_r = WHITE; JAGE_SLOT_IFS(A, N, P, S) return jage_r; }
#define JAGE_SLOT_CALL(A, N, v, S) { const uint jage_v = (v); JAGE_SLOT_IFCALLS(A, N, S) }
#else
#define JAGE_SLOT_LADDER(A, N, v, P, S, WHITE) switch (v) { JAGE_SLOT_CASES(A, N, P, S) default: break; } return WHITE;
#define JAGE_SLOT_CALL(A, N, v, S) switch (v) { JAGE_SLOT_CALLS(A, N, S) default: break; }
#endif
