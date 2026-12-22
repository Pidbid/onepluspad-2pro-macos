/* SPDX-License-Identifier: MIT */
#pragma once
/* Included at the end of NativeAdrenoABI.h. Keep the original submit record
 * as the manifest prefix and retain the Turnip method numbers unchanged. */
enum {
    NativeAdrenoMethodSetPriority = 17,
    NativeAdrenoMethodNote = 18,
    NativeAdrenoMethodSubmitManifest = 19,
    NativeAdrenoMethodGetSurfaceGen = 20,
    NativeAdrenoAbiMaxManifestAccesses = 40,
    NativeAdrenoAbiMaxManifestLegacyAccesses = 60,
    NativeAdrenoParamsOwnedCoherent = 2,
    /* Route 3 capability bits, from UniXNU/Adreno740 (MIT). */
    NativeAdrenoParamsSubmitManifest = 8,      /* method 19 accepted */
    NativeAdrenoParamsSubmitManifestSeed = 16, /* method 19 carries cpu_tag entries + method 20 */
    NativeAdrenoParamsStatusPage = 32,         /* RO 'STAT' page via IOConnectMapMemory64 */
    NativeAdrenoParamsImportRwCoherent = 128,
    NativeAdrenoParamsImportUncachedProbe = 256
};
enum { NativeAdrenoMapFlagRequireUncached = 1 };

#ifdef __cplusplus
/* Route 3 interprets bit 4 as memory pressure. Offer only implemented
 * capabilities; a seed-capable client would also expect surface generations. */
static inline uint32_t nativeMetalQueryFlags(uint32_t flags, bool native, bool statusReady)
{
    if(!native)return flags;
    return (flags & NativeAdrenoParamsHostImport) | NativeAdrenoParamsSubmitManifest |
        (statusReady ? uint32_t(NativeAdrenoParamsStatusPage) : 0u);
}
#endif

/* NativeAdrenoParamsGpuPrivate shares bit 4 with Adreno740 MemoryPressure.
 * Do not infer the A740 feature from the A830 flag. */
enum {
    NativeAdrenoManifestFlagHasManifest = 1u << 0,
    NativeAdrenoManifestFlagComplete = 1u << 1,
    NativeAdrenoManifestFlagHasCpuTags = 1u << 2,
    NativeAdrenoManifestFlagKnownMask = 0x0000ff07u,
    NativeAdrenoManifestReasonShift = 8,
    NativeAdrenoManifestReasonMask = 0xffu,
    NativeAdrenoAccessFlagRead = 1u << 30,
    NativeAdrenoAccessFlagWrite = 1u << 31,
    NativeAdrenoAccessPageCountMask = 0x3fffffffu
};
struct NativeAdrenoAbiSubmitAccessLegacy {
    uint64_t handle;              /* client BO handle from BoImport / BoAlloc */
    uint32_t offset_pages;        /* 4 KiB page offset into BO */
    uint32_t pages_and_flags;     /* [29:0] page_count (>0), bit30 READ, bit31 WRITE */
};
struct NativeAdrenoAbiSubmitAccess {
    uint64_t handle;
    uint32_t offset_pages;
    uint32_t pages_and_flags;
    uint64_t cpu_tag;             /* 0 = untracked; bit63 | ((cpu_gen & 0x7fffffff) << 32) | seed */
};
enum { NativeAdrenoAbiNoteWords = 30 };
struct NativeAdrenoAbiNote {
    uint32_t kind;                /* 1 pass, 2 pipeline */
    uint32_t count;               /* words used, <= NativeAdrenoAbiNoteWords */
    uint32_t words[NativeAdrenoAbiNoteWords];
};
/* Method 19: 3104 B base + 8 B header + 40*24 B accesses = 4080 B. */
struct NativeAdrenoAbiSubmitManifest {
    struct NativeAdrenoAbiSubmit base;            /* exact prefix */
    uint32_t                      manifest_flags; /* NativeAdrenoManifestFlag* */
    uint32_t                      access_count;   /* 0..NativeAdrenoAbiMaxManifestAccesses */
    uint64_t                      manifest_seq;   /* monotonic per-client */
    struct NativeAdrenoAbiSubmitAccess accesses[NativeAdrenoAbiMaxManifestAccesses];
};
struct NativeAdrenoAbiSurfaceGenQuery {
    uint64_t handle;              /* client BO handle from BoImport */
};
struct NativeAdrenoAbiSurfaceGenReply {
    uint64_t gen;                 /* ((overflow_gen << 32) | entry_gen); 0 if untracked */
};
/* Route 3's global status page. This is SEPARATE from the A830 'FN' fence page
 * above: different IOConnectMapMemory64 selector ('STAT' vs 'FN'), different
 * layout, and Turnip keeps using 'FN'. Both can be mapped by one client. */
enum {
    NativeAdrenoStatusPageType   = 0x53544154u, /* 'STAT' */
    NativeAdrenoStatusPageMagic  = 0x41445253u, /* 'ADRS' */
    NativeAdrenoStatusPageVer    = 1u,
    NativeAdrenoStatusIrqRetire  = 1u << 0,
    NativeAdrenoStatusPoisoned   = 1u << 1,
    NativeAdrenoStatusPreemption = 1u << 2
};
struct NativeAdrenoSharedStatus {
    uint32_t magic;               /* +0x00 */
    uint32_t version;             /* +0x04 */
    uint32_t seq;                 /* +0x08 seqlock: even stable, odd updating */
    uint32_t flags;               /* +0x0C NativeAdrenoStatus* */
    uint32_t submitted;           /* +0x10 latest issued fence */
    uint32_t global_retired;      /* +0x14 max fence with zero active jobs */
    uint32_t ring_retired[2];     /* +0x18 per-ring */
    uint32_t fault_epoch;         /* +0x20 any global or per-VM fault */
    uint32_t suspends;            /* +0x24 */
    uint32_t recovery_epoch;      /* +0x28 */
    uint32_t reserved[5];         /* +0x2C..0x3F, pad to 64 B */
};
#ifdef __cplusplus
/* Route 3 layouts — must match rust/backend-xnu-adreno/src/abi.rs exactly. */
static_assert(sizeof(NativeAdrenoAbiSubmitAccessLegacy) == 16, "ABI manifest legacy access layout");
static_assert(sizeof(NativeAdrenoAbiSubmitAccess) == 24, "ABI manifest access layout");
static_assert(sizeof(NativeAdrenoAbiSubmitManifest) == 4080, "ABI submit manifest layout");
static_assert(sizeof(NativeAdrenoAbiNote) == 4 + 4 + 30 * 4, "ABI note layout");
static_assert(sizeof(NativeAdrenoAbiSurfaceGenQuery) == 8, "ABI surface gen query layout");
static_assert(sizeof(NativeAdrenoAbiSurfaceGenReply) == 8, "ABI surface gen reply layout");
static_assert(sizeof(NativeAdrenoSharedStatus) == 64, "ABI shared 'STAT' status layout");
#endif
