// Test isolation of the Steam account for the x64 steam_api64 adapter (see the header).

#include "macky/x64_recomp/x64_steam_isolation.hpp"

#include "macky/steam_bridge/steam_bridge.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <utility>

namespace macky {

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kInvalidHandle = ~0ull;           // UGCUpdateHandle / PublishedFileUpdateHandle / UGCFileWriteStreamHandle
constexpr uint64_t kLocalHandleBase = 0x4D41434B00000000ull;
constexpr uint64_t kMaxChunk = 100ull * 1024 * 1024; // k_unMaxCloudFileChunkSize
constexpr size_t kMaxName = 260;                     // k_cchFilenameMax
constexpr int32_t kResultOk = 1;                     // k_EResultOK
constexpr int32_t kStatsStored = 1101, kAchievementStored = 1103, kFileWriteDone = 1331, kFileReadDone = 1332;

// Methods that may reach the real client: reads, session, login, input, networking and the game's own HTTP.
// Whatever is not here is not forwarded. A version ending in '*' is an interface with no typed table, forwarded whole.
struct Forward { const char* version; const char* methods; };
constexpr Forward kForward[] = {
    {"SteamClient021",
     "CreateSteamPipe BReleaseSteamPipe ConnectToGlobalUser ReleaseUser GetISteamUser GetISteamGameServer GetISteamFriends "
     "GetISteamUtils GetISteamMatchmaking GetISteamMatchmakingServers GetISteamGenericInterface GetISteamUserStats "
     "GetISteamGameServerStats GetISteamApps GetISteamNetworking GetISteamRemoteStorage GetISteamScreenshots "
     "GetISteamGameSearch RunFrame GetIPCCallCount SetWarningMessageHook BShutdownIfAllPipesClosed GetISteamHTTP "
     "GetISteamController GetISteamUGC GetISteamMusic GetISteamMusicRemote GetISteamHTMLSurface GetISteamInventory "
     "GetISteamVideo GetISteamParentalSettings GetISteamInput GetISteamParties GetISteamRemotePlay DestroyAllInterfaces"},
    {"SteamUser023",
     "GetHSteamUser BLoggedOn GetSteamID GetUserDataFolder StartVoiceRecording StopVoiceRecording GetAvailableVoice GetVoice "
     "DecompressVoice GetVoiceOptimalSampleRate GetAuthSessionTicket GetAuthTicketForWebApi BeginAuthSession EndAuthSession "
     "CancelAuthTicket UserHasLicenseForApp BIsBehindNAT RequestEncryptedAppTicket GetEncryptedAppTicket GetGameBadgeLevel "
     "GetPlayerSteamLevel BIsPhoneVerified BIsTwoFactorEnabled BIsPhoneIdentifying BIsPhoneRequiringVerification "
     "GetMarketEligibility GetDurationControl"},
    {"SteamUtils010",
     "GetSecondsSinceAppActive GetSecondsSinceComputerActive GetConnectedUniverse GetServerRealTime GetIPCountry GetImageSize "
     "GetImageRGBA GetCSERIPPort GetCurrentBatteryPower GetAppID SetOverlayNotificationPosition IsAPICallCompleted "
     "GetAPICallFailureReason GetAPICallResult RunFrame GetIPCCallCount SetWarningMessageHook IsOverlayEnabled "
     "BOverlayNeedsPresent CheckFileSignature ShowGamepadTextInput GetEnteredGamepadTextLength GetEnteredGamepadTextInput "
     "GetSteamUILanguage IsSteamRunningInVR SetOverlayNotificationInset IsSteamInBigPictureMode IsVRHeadsetStreamingEnabled "
     "IsSteamChinaLauncher InitFilterText FilterText GetIPv6ConnectivityState IsSteamRunningOnSteamDeck "
     "ShowFloatingGamepadTextInput DismissFloatingGamepadTextInput DismissGamepadTextInput"},
    {"SteamFriends018",
     "GetPersonaName GetPersonaState GetFriendCount GetFriendByIndex GetFriendRelationship GetFriendPersonaState "
     "GetFriendPersonaName GetFriendGamePlayed GetFriendPersonaNameHistory GetFriendSteamLevel GetPlayerNickname "
     "GetFriendsGroupCount GetFriendsGroupIDByIndex GetFriendsGroupName GetFriendsGroupMembersCount "
     "GetFriendsGroupMembersList HasFriend GetClanCount GetClanByIndex GetClanName GetClanTag GetClanActivityCounts "
     "DownloadClanActivityCounts GetFriendCountFromSource GetFriendFromSourceByIndex IsUserInSource GetSmallFriendAvatar "
     "GetMediumFriendAvatar GetLargeFriendAvatar RequestUserInformation RequestClanOfficerList GetClanOwner "
     "GetClanOfficerCount GetClanOfficerByIndex GetFriendRichPresence GetFriendRichPresenceKeyCount "
     "GetFriendRichPresenceKeyByIndex RequestFriendRichPresence GetCoplayFriendCount GetCoplayFriend GetFriendCoplayTime "
     "GetFriendCoplayGame GetClanChatMemberCount GetChatMemberByIndex GetClanChatMessage IsClanChatAdmin "
     "IsClanChatWindowOpenInSteam GetFriendMessage GetFollowerCount IsFollowing EnumerateFollowingList IsClanPublic "
     "IsClanOfficialGameGroup GetNumChatsWithUnreadPriorityMessages RequestEquippedProfileItems BHasEquippedProfileItem "
     "GetProfileItemPropertyString GetProfileItemPropertyUint"},
    {"STEAMAPPS_INTERFACE_VERSION008",
     "BIsSubscribed BIsLowViolence BIsCybercafe BIsVACBanned GetCurrentGameLanguage GetAvailableGameLanguages BIsSubscribedApp "
     "BIsDlcInstalled GetEarliestPurchaseUnixTime BIsSubscribedFromFreeWeekend GetDLCCount BGetDLCDataByIndex "
     "GetCurrentBetaName GetInstalledDepots GetAppInstallDir BIsAppInstalled GetAppOwner GetLaunchQueryParam "
     "GetDlcDownloadProgress GetAppBuildId"},
    {"STEAMUSERSTATS_INTERFACE_VERSION013",
     "GetStat GetAchievement GetAchievementAndUnlockTime GetAchievementIcon GetAchievementDisplayAttribute GetNumAchievements "
     "GetAchievementName RequestUserStats GetUserStat GetUserAchievement GetUserAchievementAndUnlockTime FindLeaderboard "
     "GetLeaderboardName GetLeaderboardEntryCount GetLeaderboardSortMethod GetLeaderboardDisplayType "
     "DownloadLeaderboardEntries DownloadLeaderboardEntriesForUsers GetDownloadedLeaderboardEntry GetNumberOfCurrentPlayers "
     "RequestGlobalAchievementPercentages GetMostAchievedAchievementInfo GetNextMostAchievedAchievementInfo "
     "GetAchievementAchievedPercent RequestGlobalStats GetGlobalStat GetGlobalStatHistory GetAchievementProgressLimits"},
    {"STEAMREMOTESTORAGE_INTERFACE_VERSION016",
     "GetQuota IsCloudEnabledForAccount IsCloudEnabledForApp UGCDownload GetUGCDownloadProgress GetUGCDetails UGCRead "
     "GetCachedUGCCount GetCachedUGCHandle GetPublishedFileDetails EnumerateUserPublishedFiles EnumerateUserSubscribedFiles "
     "GetPublishedItemVoteDetails GetUserPublishedItemVoteDetails EnumerateUserSharedWorkshopFiles "
     "EnumeratePublishedFilesByUserAction EnumeratePublishedWorkshopFiles"},
    // Lobbies are session state of a match, not account data. Favorites and invitations are not forwarded.
    {"SteamMatchMaking009",
     "GetFavoriteGameCount GetFavoriteGame RequestLobbyList AddRequestLobbyListStringFilter AddRequestLobbyListNumericalFilter "
     "AddRequestLobbyListNearValueFilter AddRequestLobbyListFilterSlotsAvailable AddRequestLobbyListDistanceFilter "
     "AddRequestLobbyListResultCountFilter AddRequestLobbyListCompatibleMembersFilter GetLobbyByIndex CreateLobby JoinLobby "
     "LeaveLobby GetNumLobbyMembers GetLobbyMemberByIndex GetLobbyData SetLobbyData GetLobbyDataCount GetLobbyDataByIndex "
     "DeleteLobbyData GetLobbyMemberData SetLobbyMemberData SendLobbyChatMsg GetLobbyChatEntry RequestLobbyData "
     "SetLobbyGameServer GetLobbyGameServer SetLobbyMemberLimit GetLobbyMemberLimit SetLobbyType SetLobbyJoinable "
     "GetLobbyOwner SetLobbyOwner SetLinkedLobby CheckForPSNGameBootInvite"},
    {"SteamMatchMakingServers002",
     "RequestInternetServerList RequestLANServerList RequestFriendsServerList RequestFavoritesServerList "
     "RequestHistoryServerList RequestSpectatorServerList ReleaseRequest GetServerDetails CancelQuery RefreshQuery "
     "IsRefreshing GetServerCount RefreshServer PingServer PlayerDetails ServerRules CancelServerQuery"},
    {"SteamParties002",
     "GetNumActiveBeacons GetBeaconByIndex GetBeaconDetails GetNumAvailableBeaconLocations GetAvailableBeaconLocations "
     "GetBeaconLocationData"},
    {"SteamNetworking006",
     "SendP2PPacket IsP2PPacketAvailable ReadP2PPacket AcceptP2PSessionWithUser CloseP2PSessionWithUser CloseP2PChannelWithUser "
     "GetP2PSessionState AllowP2PPacketRelay CreateListenSocket CreateP2PConnectionSocket CreateConnectionSocket DestroySocket "
     "DestroyListenSocket SendDataOnSocket IsDataAvailableOnSocket RetrieveDataFromSocket IsDataAvailable RetrieveData "
     "GetSocketInfo GetListenSocketInfo GetSocketConnectionType GetMaxPacketSize"},
    {"SteamInput006",
     "Init Shutdown SetInputActionManifestFilePath RunFrame BWaitForData BNewDataAvailable GetConnectedControllers "
     "EnableDeviceCallbacks EnableActionEventCallbacks GetActionSetHandle ActivateActionSet GetCurrentActionSet "
     "ActivateActionSetLayer DeactivateActionSetLayer DeactivateAllActionSetLayers GetActiveActionSetLayers "
     "GetDigitalActionHandle GetDigitalActionData GetDigitalActionOrigins GetStringForDigitalActionName GetAnalogActionHandle "
     "GetAnalogActionData GetAnalogActionOrigins GetGlyphPNGForActionOrigin GetGlyphSVGForActionOrigin "
     "GetGlyphForActionOrigin_Legacy GetStringForActionOrigin GetStringForAnalogActionName StopAnalogActionMomentum "
     "GetMotionData TriggerVibration TriggerVibrationExtended TriggerSimpleHapticEvent SetLEDColor Legacy_TriggerHapticPulse "
     "Legacy_TriggerRepeatedHapticPulse GetInputTypeForHandle GetControllerForGamepadIndex GetGamepadIndexForController "
     "GetStringForXboxOrigin GetGlyphForXboxOrigin GetActionOriginFromXboxOrigin TranslateActionOrigin "
     "GetDeviceBindingRevision GetRemotePlaySessionID GetSessionInputConfigurationSettings"},
    {"SteamController008",
     "Init Shutdown RunFrame GetConnectedControllers GetActionSetHandle ActivateActionSet GetCurrentActionSet "
     "ActivateActionSetLayer DeactivateActionSetLayer DeactivateAllActionSetLayers GetActiveActionSetLayers "
     "GetDigitalActionHandle GetDigitalActionData GetDigitalActionOrigins GetAnalogActionHandle GetAnalogActionData "
     "GetAnalogActionOrigins GetGlyphForActionOrigin GetStringForActionOrigin StopAnalogActionMomentum GetMotionData "
     "TriggerHapticPulse TriggerRepeatedHapticPulse TriggerVibration SetLEDColor GetInputTypeForHandle "
     "GetControllerForGamepadIndex GetGamepadIndexForController GetStringForXboxOrigin GetGlyphForXboxOrigin "
     "GetActionOriginFromXboxOrigin TranslateActionOrigin GetControllerBindingRevision"},
    {"STEAMSCREENSHOTS_INTERFACE_VERSION003", "HookScreenshots IsScreenshotsHooked"},
    {"STEAMUGC_INTERFACE_VERSION021",
     "CreateQueryUserUGCRequest CreateQueryAllUGCRequest CreateQueryUGCDetailsRequest SendQueryUGCRequest GetQueryUGCResult "
     "GetQueryUGCNumTags GetQueryUGCTag GetQueryUGCTagDisplayName GetQueryUGCPreviewURL GetQueryUGCMetadata "
     "GetQueryUGCChildren GetQueryUGCStatistic GetQueryUGCNumAdditionalPreviews GetQueryUGCAdditionalPreview "
     "GetQueryUGCNumKeyValueTags GetQueryUGCKeyValueTag GetNumSupportedGameVersions GetSupportedGameVersionData "
     "GetQueryUGCContentDescriptors ReleaseQueryUGCRequest AddRequiredTag AddRequiredTagGroup AddExcludedTag "
     "SetReturnOnlyIDs SetReturnKeyValueTags SetReturnLongDescription SetReturnMetadata SetReturnChildren "
     "SetReturnAdditionalPreviews SetReturnTotalOnly SetReturnPlaytimeStats SetLanguage SetAllowCachedResponse SetAdminQuery "
     "SetCloudFileNameFilter SetMatchAnyTag SetSearchText SetRankedByTrendDays SetTimeCreatedDateRange "
     "SetTimeUpdatedDateRange AddRequiredKeyValueTag RequestUGCDetails GetUserItemVote GetNumSubscribedItems "
     "GetSubscribedItems GetItemState GetItemInstallInfo GetItemDownloadInfo GetAppDependencies GetWorkshopEULAStatus "
     "GetUserContentDescriptorPreferences"},
    {"STEAMHTTP_INTERFACE_VERSION003",
     "CreateHTTPRequest SetHTTPRequestContextValue SetHTTPRequestNetworkActivityTimeout SetHTTPRequestHeaderValue "
     "SetHTTPRequestGetOrPostParameter SendHTTPRequest SendHTTPRequestAndStreamResponse DeferHTTPRequest PrioritizeHTTPRequest "
     "GetHTTPResponseHeaderSize GetHTTPResponseHeaderValue GetHTTPResponseBodySize GetHTTPResponseBodyData "
     "GetHTTPStreamingResponseBodyData ReleaseHTTPRequest GetHTTPDownloadProgressPct SetHTTPRequestRawPostBody "
     "CreateCookieContainer ReleaseCookieContainer SetCookie SetHTTPRequestCookieContainer SetHTTPRequestUserAgentInfo "
     "SetHTTPRequestRequiresVerifiedCertificate SetHTTPRequestAbsoluteTimeoutMS GetHTTPRequestWasTimedOut"},
    {"STEAMINVENTORY_INTERFACE_V003",
     "GetResultStatus GetResultItems GetResultItemProperty GetResultTimestamp CheckResultSteamID DestroyResult GetAllItems "
     "GetItemsByID SerializeResult DeserializeResult LoadItemDefinitions GetItemDefinitionIDs GetItemDefinitionProperty "
     "RequestEligiblePromoItemDefinitionsIDs GetEligiblePromoItemDefinitionIDs RequestPrices GetNumItemsWithPrices "
     "GetItemsWithPrices GetItemPrice"},
    {"STEAMMUSIC_INTERFACE_VERSION001", "BIsEnabled BIsPlaying GetPlaybackStatus GetVolume"},
    {"STEAMMUSICREMOTE_INTERFACE_VERSION001", "BIsCurrentMusicRemote"},
    {"STEAMREMOTEPLAY_INTERFACE_VERSION003",
     "GetSessionCount GetSessionID GetSessionSteamID GetSessionClientName GetSessionClientFormFactor "
     "BGetSessionClientResolution GetInput"},
    {"STEAMVIDEO_INTERFACE_V007", "GetVideoURL IsBroadcasting GetOPFSettings GetOPFStringForApp"},
    {"SteamNetworkingSockets*", ""},
    {"SteamNetworkingMessages*", ""},
    {"SteamNetworkingUtils*", ""},
    {"SteamMatchGameSearch*", ""},
    {"STEAMPARENTALSETTINGS_INTERFACE_VERSION*", ""},
};

bool MayForward(const std::string& version, const char* method) {
    for (const Forward& f : kForward) {
        const size_t n = std::strlen(f.version);
        if (f.version[n - 1] == '*') {
            if (!method && version.compare(0, n - 1, f.version, n - 1) == 0) return true;
            continue;
        }
        if (!method || version != f.version) continue;
        std::istringstream in(f.methods);
        for (std::string m; in >> m;) if (m == method) return true;
        return false;
    }
    return false;
}

std::string Str(X64HybridExecutor& e, int arg) { return e.Arg(arg) ? e.ReadCString(e.Arg(arg), kMaxName + 1) : std::string(); }

bool GuestBytes(X64HybridExecutor& e, uint64_t va, uint64_t size, std::vector<uint8_t>& out) {
    if (size > kMaxChunk || (size && !e.Memory().IsMapped(va, static_cast<size_t>(size)))) return false;
    out.resize(static_cast<size_t>(size));
    return size == 0 || e.ReadMem(va, out.data(), out.size());
}

template <typename T>
void Put(std::vector<uint8_t>& v, size_t at, T x) { std::memcpy(v.data() + at, &x, sizeof(x)); }

uint32_t Now() { return static_cast<uint32_t>(std::time(nullptr)); }

} // namespace

SteamIsolation::SteamIsolation(std::string dir, bool invites) : root_(std::move(dir)), files_(root_ + "/remote"), invites_(invites) {
    std::error_code ec;
    fs::create_directories(files_, ec);
    if (ec) std::fprintf(stderr, "[steam isolated] cannot create %s: every write will fail\n", files_.c_str());
    LoadStats();
    std::fprintf(stderr, "[steam isolated] test isolation on: account writes stay in %s (login and license are real)\n", root_.c_str());
}

// One flat host file per Steam name: every byte outside [A-Za-z0-9_@-] and inner dots is %XX, so a name cannot leave the folder.
std::string SteamIsolation::HostPath(const std::string& name) const {
    std::string s;
    for (size_t i = 0; i < name.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if ((c < 0x80 && std::isalnum(c)) || c == '_' || c == '-' || c == '@' || (c == '.' && i > 0)) { s += name[i]; continue; }
        char hex[4];
        std::snprintf(hex, sizeof(hex), "%%%02X", c);
        s += hex;
    }
    return files_ + "/" + s;
}

bool SteamIsolation::Write(const std::string& name, const std::vector<uint8_t>& data) {
    if (name.empty() || name.size() >= kMaxName) return false;
    const std::string path = HostPath(name), tmp = files_ + "/.tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        f.close();
        if (!f) return false;
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) return false;
    forgotten_.erase(name);
    std::fprintf(stderr, "[steam isolated] local write %s (%zu bytes)\n", name.c_str(), data.size());
    return true;
}

std::optional<std::vector<uint8_t>> SteamIsolation::Read(const std::string& name) const {
    std::error_code ec;
    if (name.empty() || !fs::is_regular_file(HostPath(name), ec)) return std::nullopt;
    std::ifstream f(HostPath(name), std::ios::binary);
    if (!f) return std::nullopt;
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

std::vector<std::pair<std::string, uint64_t>> SteamIsolation::List() const {
    std::vector<std::pair<std::string, uint64_t>> out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(files_, ec)) {
        const std::string s = entry.path().filename().string();
        if (s[0] == '.' || !entry.is_regular_file(ec)) continue;
        std::string name;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size()) { name += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)); i += 2; }
            else name += s[i];
        }
        out.emplace_back(name, entry.file_size(ec));
    }
    std::sort(out.begin(), out.end());
    return out;
}

uint64_t SteamIsolation::NewCall(int32_t id, std::vector<uint8_t> data) {
    const uint64_t h = kLocalHandleBase + ++next_;
    calls_[h] = {id, std::move(data)};
    return h;
}

bool SteamIsolation::IsLocalCall(uint64_t call) { return (call >> 32) == (kLocalHandleBase >> 32); }

std::optional<SteamIsolation::Message> SteamIsolation::TakeCallResult(uint64_t call) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = calls_.find(call);
    if (it == calls_.end()) return std::nullopt;
    Message m = std::move(it->second);
    calls_.erase(it);
    return m;
}

std::vector<SteamIsolation::Message> SteamIsolation::TakeBroadcasts() {
    std::lock_guard<std::mutex> lk(mu_);
    return std::exchange(broadcasts_, {});
}

void SteamIsolation::FixQuota(X64HybridExecutor& e) {
    std::lock_guard<std::mutex> lk(mu_);
    uint64_t total = 0, used = 0;
    if (!e.Arg(1) || !e.Arg(2) || !e.ReadU64(e.Arg(1), total)) return;
    for (const auto& f : List()) used += f.second;
    e.WriteU64(e.Arg(2), total > used ? total - used : 0);
}

SteamIsolation::Result SteamIsolation::Call(const std::string& version, const char* method, int native_slot, X64CpuState& cpu,
                                            X64HybridExecutor& e, void* native) {
    std::lock_guard<std::mutex> lk(mu_);
    if (method) {
        std::optional<Result> r;
        if (version == "STEAMREMOTESTORAGE_INTERFACE_VERSION016") r = Storage(method, e);
        else if (version == "STEAMUSERSTATS_INTERFACE_VERSION013") r = Stats(method, cpu, e, native, native_slot);
        else if (version == "SteamUtils010") r = Utils(method, e);
        if (r) return *r;
    }
    if (MayForward(version, method)) return {true, 0, nullptr};
    if (invites_ && method && version == "SteamMatchMaking009" && std::strcmp(method, "InviteUserToLobby") == 0) return {true, 0, nullptr};
    if (logged_.insert(version + "::" + (method ? method : "")).second)
        std::fprintf(stderr, "[steam isolated] %s::%s not forwarded to the real Steam\n", version.c_str(), method ? method : "(untyped)");
    const std::string m = method ? method : "";
    if (m == "StartItemUpdate" || m == "CreatePublishedFileUpdateRequest") return {false, kInvalidHandle, nullptr};
    if (m == "SetRichPresence") return {false, 1, nullptr}; // accepted, shown to nobody
    return {};
}

std::optional<SteamIsolation::Result> SteamIsolation::Storage(const std::string& m, X64HybridExecutor& e) {
    auto val = [](uint64_t v) { return Result{false, v, nullptr}; };
    auto s32 = [&](int arg) { return static_cast<int32_t>(e.Arg(arg)); };
    std::error_code ec;
    if (m == "FileWrite" || m == "FileWriteAsync") {
        std::vector<uint8_t> data;
        const bool ok = s32(3) >= 0 && GuestBytes(e, e.Arg(2), static_cast<uint32_t>(s32(3)), data) && Write(Str(e, 1), data);
        if (m == "FileWrite") return val(ok);
        if (!ok) return val(0);
        std::vector<uint8_t> p(4);
        Put(p, 0, kResultOk);
        return val(NewCall(kFileWriteDone, std::move(p)));
    }
    if (m == "FileRead") {
        const auto data = Read(Str(e, 1));
        if (!data || s32(3) <= 0) return val(0);
        const size_t n = std::min<size_t>(data->size(), static_cast<size_t>(s32(3)));
        return val(n && e.WriteMem(e.Arg(2), data->data(), n) ? n : 0);
    }
    if (m == "FileReadAsync") {
        const auto data = Read(Str(e, 1));
        const uint64_t off = static_cast<uint32_t>(e.Arg(2)), want = static_cast<uint32_t>(e.Arg(3));
        if (!data || off > data->size()) return val(0);
        const uint64_t n = std::min<uint64_t>(want, data->size() - off);
        std::vector<uint8_t> p(24); // SteamAPICall_t, EResult, offset, read (Windows packing: 8)
        const uint64_t h = NewCall(kFileReadDone, {});
        Put(p, 0, h); Put(p, 8, kResultOk); Put(p, 12, static_cast<uint32_t>(off)); Put(p, 16, static_cast<uint32_t>(n));
        calls_[h].data = std::move(p);
        reads_[h].assign(data->begin() + static_cast<ptrdiff_t>(off), data->begin() + static_cast<ptrdiff_t>(off + n));
        return val(h);
    }
    if (m == "FileReadAsyncComplete") {
        auto it = reads_.find(e.Arg(1));
        if (it == reads_.end() || static_cast<uint32_t>(e.Arg(3)) < it->second.size()) return val(0);
        const bool ok = it->second.empty() || e.WriteMem(e.Arg(2), it->second.data(), it->second.size());
        reads_.erase(it);
        return val(ok);
    }
    if (m == "FileWriteStreamOpen") {
        const std::string name = Str(e, 1);
        if (name.empty() || name.size() >= kMaxName) return val(kInvalidHandle);
        const uint64_t h = kLocalHandleBase + ++next_;
        streams_[h].name = name;
        return val(h);
    }
    if (m == "FileWriteStreamWriteChunk") {
        auto it = streams_.find(e.Arg(1));
        std::vector<uint8_t> data;
        if (it == streams_.end() || s32(3) < 0 || !GuestBytes(e, e.Arg(2), static_cast<uint32_t>(s32(3)), data)) return val(0);
        it->second.data.insert(it->second.data.end(), data.begin(), data.end());
        return val(1);
    }
    if (m == "FileWriteStreamClose" || m == "FileWriteStreamCancel") {
        auto it = streams_.find(e.Arg(1));
        if (it == streams_.end()) return val(0);
        const Stream s = std::move(it->second);
        streams_.erase(it);
        return val(m == "FileWriteStreamCancel" || Write(s.name, s.data));
    }
    const std::string name = m.rfind("File", 0) == 0 || m == "GetFileSize" || m == "GetFileTimestamp" || m == "SetSyncPlatforms" ||
                                     m == "GetSyncPlatforms" ? Str(e, 1) : std::string();
    const bool exists = !name.empty() && fs::is_regular_file(HostPath(name), ec);
    if (m == "FileExists") return val(exists);
    if (m == "FilePersisted") return val(exists && !forgotten_.count(name));
    if (m == "FileForget") { if (exists) forgotten_.insert(name); return val(exists); }
    if (m == "FileDelete") { forgotten_.erase(name); return val(exists && fs::remove(HostPath(name), ec)); }
    if (m == "GetFileSize") return val(exists ? static_cast<uint32_t>(fs::file_size(HostPath(name), ec)) : 0);
    if (m == "GetFileTimestamp") {
        if (!exists) return val(0);
        const auto age = fs::file_time_type::clock::now() - fs::last_write_time(HostPath(name), ec);
        return val(static_cast<uint64_t>(std::time(nullptr) - std::chrono::duration_cast<std::chrono::seconds>(age).count()));
    }
    if (m == "SetSyncPlatforms") { if (exists) platforms_[name] = static_cast<uint32_t>(e.Arg(2)); return val(exists); }
    if (m == "GetSyncPlatforms") {
        if (!exists) return val(0);
        const auto it = platforms_.find(name);
        return val(it == platforms_.end() ? 0xFFFFFFFFull : it->second); // k_ERemoteStoragePlatformAll
    }
    if (m == "GetFileCount") return val(List().size());
    if (m == "GetFileNameAndSize") {
        const auto files = List();
        const int32_t i = s32(1);
        const bool ok = i >= 0 && static_cast<size_t>(i) < files.size();
        if (e.Arg(2)) e.WriteU32(e.Arg(2), ok ? static_cast<uint32_t>(files[static_cast<size_t>(i)].second) : 0);
        return Result{false, 0, names_.insert(ok ? files[static_cast<size_t>(i)].first : std::string()).first->c_str()};
    }
    if (m == "SetCloudEnabledForApp") { cloud_enabled_ = (e.Arg(1) & 0xFF) != 0; return val(0); }
    if (m == "IsCloudEnabledForApp" && cloud_enabled_) return val(*cloud_enabled_);
    if (m == "BeginFileWriteBatch") return val(!std::exchange(batch_, true));
    if (m == "EndFileWriteBatch") return val(std::exchange(batch_, false));
    if (m == "GetLocalFileChangeCount") return val(0); // no other machine syncs this folder
    if (m == "GetLocalFileChange") return Result{false, 0, names_.insert(std::string()).first->c_str()};
    return std::nullopt; // FileShare and the Workshop writes fall to the forward list, which does not have them
}

std::optional<SteamIsolation::Result> SteamIsolation::Stats(const std::string& m, X64CpuState& cpu, X64HybridExecutor& e,
                                                            void* native, int native_slot) {
    auto val = [](uint64_t v) { return Result{false, v, nullptr}; };
    // Reads of the real client, to accept only the names the game's schema has (Itanium slots of version 013).
    void** vt = *reinterpret_cast<void***>(native);
    auto known_int = [&](const std::string& n) { int32_t v = 0; return reinterpret_cast<bool (*)(void*, const char*, int32_t*)>(vt[0])(native, n.c_str(), &v); };
    auto known_float = [&](const std::string& n) { float v = 0; return reinterpret_cast<bool (*)(void*, const char*, float*)>(vt[1])(native, n.c_str(), &v); };
    auto real_achieved = [&](const std::string& n, bool& on) { return reinterpret_cast<bool (*)(void*, const char*, bool*)>(vt[5])(native, n.c_str(), &on); };
    // The overlay's view of an achievement; nullopt: the real value stands.
    auto local_achievement = [&](const std::string& n) -> std::optional<Achievement> {
        if (auto it = achievements_.find(n); it != achievements_.end()) return it->second;
        bool on = false;
        if (reset_achievements_ && real_achieved(n, on)) return Achievement{};
        return std::nullopt;
    };
    auto announce = [&](const std::string& n, uint32_t cur, uint32_t max) { // UserAchievementStored_t
        std::vector<uint8_t> p(152);
        Put(p, 0, static_cast<uint64_t>(steam_bridge::GetStatus().app_id));
        std::memcpy(p.data() + 9, n.data(), std::min<size_t>(n.size(), 127));
        Put(p, 140, cur); Put(p, 144, max);
        broadcasts_.push_back({kAchievementStored, std::move(p)});
    };

    if (m == "SetStat" || m == "GetStat") {
        // The two overloads share a name; the Itanium slot tells them apart (int 0 / 2, float 1 / 3).
        const bool is_float = m == "SetStat" ? native_slot == 3 : native_slot == 1;
        const std::string n = Str(e, 1);
        if (m == "SetStat") {
            if (!(is_float ? known_float(n) : known_int(n))) return val(0);
            if (is_float) std::memcpy(&floats_[n], &cpu.ymm[2], 4);
            else ints_[n] = static_cast<int32_t>(e.Arg(2));
            return val(1);
        }
        uint32_t bits = 0;
        if (is_float && floats_.count(n)) std::memcpy(&bits, &floats_[n], 4);
        else if (!is_float && ints_.count(n)) bits = static_cast<uint32_t>(ints_[n]);
        else if (!reset_stats_ || !(is_float ? known_float(n) : known_int(n))) return std::nullopt;
        return val(e.Arg(2) && e.WriteU32(e.Arg(2), bits));
    }
    if (m == "SetAchievement" || m == "ClearAchievement") {
        const std::string n = Str(e, 1);
        bool on = false;
        if (!real_achieved(n, on)) return val(0);
        if (const auto a = local_achievement(n)) on = a->achieved;
        const bool set = m == "SetAchievement";
        if (set != on) {
            achievements_[n] = {set, set ? Now() : 0};
            if (set) unstored_.insert(n); else unstored_.erase(n);
        }
        return val(1);
    }
    if (m == "GetAchievement" || m == "GetAchievementAndUnlockTime") {
        const auto a = local_achievement(Str(e, 1));
        if (!a) return std::nullopt;
        const uint8_t on = a->achieved ? 1 : 0;
        if (e.Arg(2)) e.WriteMem(e.Arg(2), &on, 1);
        if (m != "GetAchievement" && e.Arg(3)) e.WriteU32(e.Arg(3), a->time);
        return val(1);
    }
    if (m == "IndicateAchievementProgress") {
        const std::string n = Str(e, 1);
        bool on = false;
        if (!real_achieved(n, on)) return val(0);
        if (const auto a = local_achievement(n)) on = a->achieved;
        const uint32_t cur = static_cast<uint32_t>(e.Arg(2)), max = static_cast<uint32_t>(e.Arg(3));
        if (on || cur >= max) return val(0);
        announce(n, cur, max);
        return val(1);
    }
    if (m == "StoreStats") {
        if (!SaveStats()) return val(0);
        std::vector<uint8_t> p(16); // UserStatsStored_t
        Put(p, 0, static_cast<uint64_t>(steam_bridge::GetStatus().app_id));
        Put(p, 8, kResultOk);
        broadcasts_.push_back({kStatsStored, std::move(p)});
        for (const std::string& n : unstored_) announce(n, 0, 0);
        unstored_.clear();
        return val(1);
    }
    if (m == "ResetAllStats") {
        ints_.clear(); floats_.clear();
        reset_stats_ = true;
        if (e.Arg(1) & 0xFF) { achievements_.clear(); unstored_.clear(); reset_achievements_ = true; }
        return val(SaveStats());
    }
    return std::nullopt; // UpdateAvgRateStat and the leaderboard writes are not on the forward list
}

// Results of the local asynchronous calls, for a guest that polls instead of registering a CCallResult.
std::optional<SteamIsolation::Result> SteamIsolation::Utils(const std::string& m, X64HybridExecutor& e) {
    if (m != "IsAPICallCompleted" && m != "GetAPICallFailureReason" && m != "GetAPICallResult") return std::nullopt;
    if (!IsLocalCall(e.Arg(1))) return std::nullopt;
    const uint8_t failed = 0;
    const auto it = calls_.find(e.Arg(1));
    if (m == "GetAPICallFailureReason") return Result{false, 0xFFFFFFFFull, nullptr}; // k_ESteamAPICallFailureNone
    if (m == "IsAPICallCompleted") {
        if (e.Arg(2)) e.WriteMem(e.Arg(2), &failed, 1);
        return Result{false, it != calls_.end(), nullptr};
    }
    const size_t cb = static_cast<uint32_t>(e.Arg(3));
    if (it == calls_.end() || static_cast<int32_t>(e.Arg(4)) != it->second.callback_id || cb < it->second.data.size()) return Result{};
    const bool ok = e.WriteMem(e.Arg(2), it->second.data.data(), it->second.data.size());
    if (e.Arg(5)) e.WriteMem(e.Arg(5), &failed, 1);
    calls_.erase(it);
    return Result{false, ok, nullptr};
}

// stats.txt: "reset <stats> <achievements>", "i <value> <name>", "f <bits> <name>", "a <0|1> <time> <name>".
void SteamIsolation::LoadStats() {
    std::ifstream f(root_ + "/stats.txt");
    for (std::string line; std::getline(f, line);) {
        std::istringstream in(line);
        std::string kind, name;
        in >> kind;
        if (kind == "reset") { in >> reset_stats_ >> reset_achievements_; continue; }
        if (kind == "a") {
            Achievement a;
            in >> a.achieved >> a.time;
            std::getline(in >> std::ws, name);
            achievements_[name] = a;
            continue;
        }
        long long v = 0;
        in >> v;
        std::getline(in >> std::ws, name);
        if (kind == "i") ints_[name] = static_cast<int32_t>(v);
        if (kind == "f") { const uint32_t bits = static_cast<uint32_t>(v); std::memcpy(&floats_[name], &bits, 4); }
    }
}

bool SteamIsolation::SaveStats() const {
    std::ofstream f(root_ + "/stats.txt", std::ios::trunc);
    f << "reset " << reset_stats_ << ' ' << reset_achievements_ << '\n';
    for (const auto& [n, v] : ints_) f << "i " << v << ' ' << n << '\n';
    for (const auto& [n, v] : floats_) { uint32_t bits = 0; std::memcpy(&bits, &v, 4); f << "f " << bits << ' ' << n << '\n'; }
    for (const auto& [n, a] : achievements_) f << "a " << a.achieved << ' ' << a.time << ' ' << n << '\n';
    f.close();
    return static_cast<bool>(f);
}

} // namespace macky
