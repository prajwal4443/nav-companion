#include "NotificationCenter.h"

#include <algorithm>

namespace board {

void NotificationCenter::receiveNotification(const PhoneNotification &notification, const std::string &bundleIdentifier,
                                             bool isPreExisting, double nowSeconds) {
    recordSeenApp(bundleIdentifier);
    if (areAllHidden || (!notification.isCall && isBlocked(bundleIdentifier))) return;
    if (notification.uid != 0 &&
        std::find(clearedUids.begin(), clearedUids.end(), notification.uid) != clearedUids.end()) {
        return;
    }
    removeNotification(notification.uid);  // iOS re-sends one it modified
    size_t keptCount = std::min(notificationCount, CAPACITY - 1);
    std::move_backward(notifications.begin(), notifications.begin() + keptCount, notifications.begin() + keptCount + 1);
    notifications[0] = notification;
    notificationCount = keptCount + 1;
    if (isPreExisting) return;
    bannerUid = notification.uid;
    bannerShownAtSeconds = nowSeconds;
}

void NotificationCenter::removeNotification(uint32_t uid) {
    auto *found = std::find_if(notifications.begin(), notifications.begin() + notificationCount,
                               [uid](const PhoneNotification &notification) { return notification.uid == uid; });
    if (found == notifications.begin() + notificationCount) return;
    std::move(found + 1, notifications.begin() + notificationCount, found);
    notificationCount--;
    if (bannerUid == uid) bannerUid = 0;
    if (view == View::DETAIL && detailUid == uid) view = isDetailFromList ? View::LIST : View::NONE;
    listScrollRows = std::min(listScrollRows, std::max(0, static_cast<int>(notificationCount) - 1));
}

void NotificationCenter::receiveAppRules(const std::string &newlineSeparatedRules) {
    ruleApps.clear();
    isAllowListRule = false;
    areAllHidden = newlineSeparatedRules == "OFF";
    if (areAllHidden) {
        notificationCount = 0;
        bannerUid = 0;
        view = View::NONE;
        return;
    }
    size_t lineStart = 0;
    while (lineStart < newlineSeparatedRules.size() && ruleApps.size() < MAX_APP_RULES) {
        size_t lineEnd = std::min(newlineSeparatedRules.find('\n', lineStart), newlineSeparatedRules.size());
        std::string line = newlineSeparatedRules.substr(lineStart, lineEnd - lineStart);
        if (lineStart == 0 && line == "ALLOW") {
            isAllowListRule = true;
        } else if (!line.empty()) {
            ruleApps.push_back(line);
        }
        lineStart = lineEnd + 1;
    }
}

bool NotificationCenter::isBlocked(const std::string &bundleIdentifier) const {
    bool isListed = std::find(ruleApps.begin(), ruleApps.end(), bundleIdentifier) != ruleApps.end();
    return isAllowListRule ? !isListed : isListed;
}

void NotificationCenter::recordSeenApp(const std::string &bundleIdentifier) {
    if (bundleIdentifier.empty() || bundleIdentifier.find('\n') != std::string::npos) return;
    size_t lineStart = 0;
    size_t appCount = 0;
    while (lineStart < seenApps.size()) {
        size_t lineEnd = std::min(seenApps.find('\n', lineStart), seenApps.size());
        if (seenApps.compare(lineStart, lineEnd - lineStart, bundleIdentifier) == 0) return;
        appCount++;
        lineStart = lineEnd + 1;
    }
    if (appCount >= MAX_APPS) return;
    if (!seenApps.empty()) seenApps += '\n';
    seenApps += bundleIdentifier;
    seenAppsChangeCount++;
}

void NotificationCenter::rememberCleared(uint32_t uid) {
    clearedUids[nextClearedSlot] = uid;
    nextClearedSlot = (nextClearedSlot + 1) % REMEMBERED_CLEARED;
}

void NotificationCenter::clearNotification(uint32_t uid) {
    rememberCleared(uid);
    removeNotification(uid);
}

void NotificationCenter::clearAll() {
    for (size_t index = 0; index < notificationCount; index++) rememberCleared(notifications[index].uid);
    notificationCount = 0;
    bannerUid = 0;
    listScrollRows = 0;
    if (view == View::DETAIL) view = View::LIST;
}

const PhoneNotification *NotificationCenter::findNotification(uint32_t uid) const {
    for (size_t index = 0; index < notificationCount; index++) {
        if (notifications[index].uid == uid) return &notifications[index];
    }
    return nullptr;
}

const PhoneNotification *NotificationCenter::findBanner(double nowSeconds) const {
    if (bannerUid == 0 || findView(nowSeconds) != View::NONE) return nullptr;
    const PhoneNotification *banner = findNotification(bannerUid);
    if (banner == nullptr) return nullptr;
    double shownSeconds = banner->isCall ? CALL_BANNER_SECONDS : BANNER_SECONDS;
    return nowSeconds - bannerShownAtSeconds < shownSeconds ? banner : nullptr;
}

NotificationCenter::View NotificationCenter::findView(double nowSeconds) const {
    return nowSeconds - lastTouchAtSeconds < OPEN_IDLE_SECONDS ? view : View::NONE;
}

const PhoneNotification *NotificationCenter::findDetail() const {
    return view == View::DETAIL ? findNotification(detailUid) : nullptr;
}

void NotificationCenter::openList(double nowSeconds) {
    view = View::LIST;
    listTab = ListTab::NOTIFICATIONS;
    listScrollRows = 0;
    lastTouchAtSeconds = nowSeconds;
    bannerUid = 0;
}

void NotificationCenter::openDetail(uint32_t uid, double nowSeconds) {
    if (findNotification(uid) == nullptr) return;
    isDetailFromList = findView(nowSeconds) == View::LIST;
    view = View::DETAIL;
    detailUid = uid;
    lastTouchAtSeconds = nowSeconds;
    bannerUid = 0;
}

void NotificationCenter::showListTab(ListTab tab, double nowSeconds) {
    listTab = tab;
    listScrollRows = 0;
    lastTouchAtSeconds = nowSeconds;
}

void NotificationCenter::openCallDetail(uint32_t id, double nowSeconds) {
    view = View::CALL_DETAIL;
    callDetailId = id;
    lastTouchAtSeconds = nowSeconds;
}

void NotificationCenter::closeDetail(double nowSeconds) {
    view = isDetailFromList || view == View::CALL_DETAIL ? View::LIST : View::NONE;
    lastTouchAtSeconds = nowSeconds;
}

void NotificationCenter::closeView() { view = View::NONE; }

void NotificationCenter::scrollList(int rowDelta, int visibleRows, double nowSeconds) {
    int lastFirstRow = std::max(0, static_cast<int>(notificationCount) - visibleRows);
    listScrollRows = std::clamp(listScrollRows + rowDelta, 0, lastFirstRow);
    lastTouchAtSeconds = nowSeconds;
}

}  // namespace board
