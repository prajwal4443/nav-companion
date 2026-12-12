// The board's own notification centre: the last few phone notifications from allowed apps, a short banner for each
// new one, and the pull-down list and full view the rider opens by touch. Plain C++, driven by the frame builder.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "PhoneNotification.h"

namespace board {

// A finished touch on the screen, in screen pixels.
struct TouchGesture {
    enum class Kind : uint8_t { TAP, SWIPE_DOWN, SWIPE_UP, SWIPE_SIDEWAYS };
    Kind kind = Kind::TAP;
    int16_t startX = 0;
    int16_t startY = 0;
    int16_t endX = 0;
    int16_t endY = 0;
};

class NotificationCenter {
public:
    static constexpr size_t CAPACITY = 10;
    // Seen apps go to the phone in one 512-byte characteristic; the rules come back the same way.
    static constexpr size_t MAX_APPS = 24;
    static constexpr size_t MAX_APP_RULES = 48;
    static constexpr double BANNER_SECONDS = 10.0;
    // A ringing call keeps its banner until the phone removes the call, at most this long.
    static constexpr double CALL_BANNER_SECONDS = 60.0;
    // The list or full view closes by itself after this long without a touch, so the map comes back mid-ride.
    static constexpr double OPEN_IDLE_SECONDS = 15.0;

    // The pull-down screen has two tabs: notifications and calls (the call log lives in CallLog; the views here).
    enum class View : uint8_t { NONE, LIST, DETAIL, CALL_DETAIL };
    enum class ListTab : uint8_t { NOTIFICATIONS, CALLS };

    // Keeps it (newest first, the oldest dropped when full) unless its app is blocked; calls always pass. A new one
    // also gets the banner; one already on the phone when the board connected (`isPreExisting`) only goes in the list.
    void receiveNotification(const PhoneNotification &notification, const std::string &bundleIdentifier,
                             bool isPreExisting, double nowSeconds);
    // The phone removed it (read, cleared, call answered): off the list, the banner and the full view.
    void removeNotification(uint32_t uid);

    // The phone's app rules, newline-separated bundle identifiers: the apps it hides, or, when the first line is
    // "ALLOW", the only apps it shows; a lone "OFF" hides every notification, calls too. Replaces the previous rules.
    void receiveAppRules(const std::string &newlineSeparatedRules);
    // Every app seen so far, newline-separated, for the phone's app list; the version changes with it.
    const std::string &listSeenApps() const { return seenApps; }
    int seenAppsVersion() const { return seenAppsChangeCount; }

    const PhoneNotification *findBanner(double nowSeconds) const;
    View findView(double nowSeconds) const;
    size_t countNotifications() const { return notificationCount; }
    // Newest first.
    const PhoneNotification &lookupNotification(size_t index) const { return notifications[index]; }
    const PhoneNotification *findDetail() const;
    int firstListRow() const { return listScrollRows; }
    ListTab findListTab() const { return listTab; }
    uint32_t findCallDetailId() const { return callDetailId; }
    // The phone said "OFF": no notifications and no calls on the board.
    bool isHidingEverything() const { return areAllHidden; }

    void openList(double nowSeconds);
    void openDetail(uint32_t uid, double nowSeconds);
    void showListTab(ListTab tab, double nowSeconds);
    // A call from the Calls tab (CallRecord::id).
    void openCallDetail(uint32_t id, double nowSeconds);
    // From the full view: back to the list when it was opened from there, else closed.
    void closeDetail(double nowSeconds);
    void closeView();
    void scrollList(int rowDelta, int visibleRows, double nowSeconds);
    void dismissBanner() { bannerUid = 0; }
    // Off the board only (the phone keeps them); remembered, so the phone re-sending them on reconnect does not
    // bring them back.
    void clearNotification(uint32_t uid);
    void clearAll();

private:
    std::array<PhoneNotification, CAPACITY> notifications;
    size_t notificationCount = 0;
    uint32_t bannerUid = 0;
    double bannerShownAtSeconds = 0;
    View view = View::NONE;
    uint32_t detailUid = 0;
    uint32_t callDetailId = 0;
    ListTab listTab = ListTab::NOTIFICATIONS;
    bool isDetailFromList = false;
    int listScrollRows = 0;
    double lastTouchAtSeconds = 0;
    static constexpr size_t REMEMBERED_CLEARED = 32;
    std::array<uint32_t, REMEMBERED_CLEARED> clearedUids = {};
    size_t nextClearedSlot = 0;
    std::vector<std::string> ruleApps;
    bool isAllowListRule = false;  // ruleApps are the apps shown, not the apps hidden
    bool areAllHidden = false;
    std::string seenApps;
    int seenAppsChangeCount = 0;

    bool isBlocked(const std::string &bundleIdentifier) const;
    void rememberCleared(uint32_t uid);
    void recordSeenApp(const std::string &bundleIdentifier);
    const PhoneNotification *findNotification(uint32_t uid) const;
};

}  // namespace board
