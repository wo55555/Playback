#pragma once

#include "playback/platform/android/mc/anchors/RuntimeImage.h"
#include "playback/platform/android/runtime/AndroidGameAnchors.h"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::platform::android::anchors_detail {

inline constexpr std::string_view kStrLrcRenderSky    = "Level renderer camera - Render sky";
inline constexpr std::string_view kStrLrcRenderClouds = "Level renderer camera - Render clouds";

struct LvTickCand {
    int       slot   = -1;
    uintptr_t fn     = 0;
    size_t    size   = 0;
    size_t    blrCnt = 0;
};

struct WeatherApplySiteHit {
    uintptr_t            site = 0;
    std::vector<int32_t> floatOffs;
};

struct FusedTextScanResults {
    std::vector<std::pair<uint32_t, uintptr_t>> componentHashes;
    std::vector<std::pair<uintptr_t, size_t>>   weatherCtorCalls; // (target, wordIdx)
    std::vector<WeatherApplySiteHit>            weatherApplyHits;
    std::vector<uintptr_t>                      dimTypePatHits;
    std::vector<uintptr_t>                      particleTickHits;
    std::vector<uintptr_t>                      subChunkStateHits;
};

struct ResolveContext {
    using Addresses     = std::vector<uintptr_t>;
    using FunctionSlots = std::unordered_map<uintptr_t, int>;
    using StringHits    = std::vector<std::pair<uintptr_t, std::string>>;

    ResolveContext(RuntimeImage& image, AndroidGameAnchors& result) : img(image), out(result) {}
    ResolveContext(ResolveContext const&)            = delete;
    ResolveContext& operator=(ResolveContext const&) = delete;
    ResolveContext(ResolveContext&&)                 = delete;
    ResolveContext& operator=(ResolveContext&&)      = delete;

    RuntimeImage&       img;
    AndroidGameAnchors& out;

    RodataExactCache                                 exactCache;
    std::unordered_map<std::string, VtableCandidate> vtables;
    FunctionSlots                                    ciMap;
    FunctionSlots                                    lvMap;
    FunctionSlots                                    lrpMap;
    FunctionSlots                                    lrcMap;

    // Finish filtering and moving these strings before creating views. Destruction
    // runs in reverse order, so the views and cache expire before their backing storage.
    std::vector<StringHits>       substrResults;
    StringHits                    pickHits;
    StringHits                    blockHits;
    StringHits                    updateHits;
    std::vector<std::string_view> lambdaZtsStrings;
    RodataExactCache              lambdaExactCache;
    Addresses                     lvIlgdLamVts;
    Addresses                     lpLamSlot6Fns;
    Addresses                     gevLamSlot6Fns;

    Addresses hitsIgpsRender;
    Addresses hitsPtr;
    Addresses hitsReqLeave;
    Addresses hitsReqLeaveAsy;
    Addresses hitsPauseScreen;
    Addresses hitsNoBlockSource;
    Addresses hitsProgressScreen;
    Addresses hitsWorldLoadingProgressScreen;
    Addresses hitsLvTick;
    Addresses hitsHideHud;
    Addresses hitsMcFrameUpdateUpper;
    Addresses hitsMcFrameUpdateLower;
    Addresses hitsMcFrameUpdate;
    Addresses hitsMcOuterUpdate;
    Addresses hitsUpdateGraphics;
    Addresses hitsClearColorDepthScene;
    Addresses hitsLrcRenderSky;
    Addresses hitsLrcRenderClouds;
    Addresses hitsRenderChunkBuild;
    Addresses hitsNoRendererFound;
    Addresses hitsPreRenderUpdate;
    Addresses hitsLrcRender;

    Addresses                                extraLvTickScope;
    Addresses                                extraIgpsScope;
    Addresses                                extraPreScope;
    Addresses                                extraRenScope;
    Addresses                                emplaceVts;
    Addresses                                pickVts;
    Addresses                                sizeVts;
    Addresses                                uiSizeVts;
    Addresses                                uiSizeAndScaleVts;
    Addresses                                popEventVts;
    Addresses                                rprBindVts;
    RodataExactCache                         nbtKeys;
    std::unordered_map<uintptr_t, Addresses> xrefMap;

    std::set<uintptr_t>                                         guiDataCtorFns;
    std::vector<std::set<uintptr_t>>                            emplaceHelperSets;
    std::vector<LvTickCand>                                     lvTickStructCands;
    std::unordered_map<uintptr_t, std::vector<BranchCallerHit>> branchCallerMap;

    uintptr_t            lrLo                    = 0;
    uintptr_t            lrHi                    = 0;
    uintptr_t            lrpFovVa                = 0;
    uintptr_t            mgUpdateGraphicsBodyVa  = 0;
    uintptr_t            mcFrameUpdateVa         = 0;
    uintptr_t            igpsRenderLevelVa       = 0;
    uintptr_t            cnhHandleAddItemActorVa = 0;
    FusedTextScanResults fusedTextHits;

    void                           addErr(std::string msg);
    [[nodiscard]] Addresses const& getSlots(char const* key) const;
    [[nodiscard]] Addresses        lookupExact(std::string_view key) const;
    [[nodiscard]] Addresses        collectXrefs(Addresses const& vas) const;
    [[nodiscard]] std::vector<int> slotsFromXrefs(Addresses const& pcs, FunctionSlots const& fnToSlot) const;
    [[nodiscard]] Addresses        xrefsViaStrOrScope(Addresses const& strVas, Addresses const& scopeVas) const;
    [[nodiscard]] Addresses        collectLambdaVtablesFromHits(StringHits const& hits) const;
    [[nodiscard]] Addresses        collectLambdaSlot6FromHits(StringHits const& hits) const;
    [[nodiscard]] bool             concreteEntry(uintptr_t fn) const;
};

[[nodiscard]] bool savesSret(uint32_t w);
[[nodiscard]] bool resolveIndexAndPreCandidates(ResolveContext& ctx);
void               resolveCoreAnchors(ResolveContext& ctx);
void               resolveWorldAccessAnchors(ResolveContext& ctx);
void               resolveActorAndCameraAnchors(ResolveContext& ctx);
void               resolveNetworkAnchors(ResolveContext& ctx);
void               resolveActorWriteCompletionAnchors(ResolveContext& ctx);
void               resolveWorldLaunchAnchors(ResolveContext& ctx);
void               resolveUiAndOfflineTimeAnchors(ResolveContext& ctx);
void               resolveGraphicsAndRenderChunkAnchors(ResolveContext& ctx);
void               resolveFmodAnchors(ResolveContext& ctx);
void               resolveEntityRenderAnchors(ResolveContext& ctx);
void               resolveSubChunkAndLevelChunkAnchors(ResolveContext& ctx);
void               resolveResourcePackAnchors(ResolveContext& ctx);
void               resolveGlExportAnchors(ResolveContext& ctx);

[[nodiscard]] int virtualSlot(uint32_t const* ins, size_t at);

void resolveScenePop(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    std::vector<uintptr_t> const& eventRefs
);
void resolveFetchEntity(RuntimeImage const& img, AndroidGameAnchors& out, std::vector<uintptr_t> const& slots);
void resolveBlockUpdates(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    std::vector<uintptr_t> const& callbacks
);
void resolveEquipment(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    uintptr_t                     armorHandler,
    uintptr_t                     equipmentHandler
);
void resolveBlockEntity(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    std::vector<uintptr_t> const& callbacks
);
void resolveBlockClip(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& blocks,
    std::vector<uintptr_t> const& dims,
    std::vector<uintptr_t> const& commandRefs,
    std::vector<uintptr_t> const& callbacks,
    std::vector<uintptr_t> const& callbackRefs
);
void collectGuiScaleOffsets(
    RuntimeImage const& img,
    uintptr_t           fn,
    uint32_t const*     ins,
    size_t              count,
    std::set<int32_t>&  offsets
);

} // namespace playback::platform::android::anchors_detail
