#include "RecentPlaces.h"

#include <cstring>

#include "PhoneNotification.h"

namespace board {

bool RecentPlaces::receivePlace(const uint8_t *bytes, size_t length) {
    if (length < 3) return false;
    size_t index = bytes[1];
    size_t count = bytes[2];
    if (count > MAX_PLACES || (count > 0 && index >= count)) return false;
    if (index == 0 || places.size() != count) places.assign(count, Place{});
    if (count == 0) {
        isListOpen = false;
        return true;
    }
    const char *text = reinterpret_cast<const char *>(bytes + 3);
    size_t textLength = length - 3;
    const void *separator = std::memchr(text, 0, textLength);
    size_t titleLength = separator ? static_cast<const char *>(separator) - text : textLength;
    std::string title(text, titleLength);
    std::string subtitle = separator ? std::string(text + titleLength + 1, textLength - titleLength - 1) : std::string();
    places[index].title = PhoneNotification::convertToDisplayText(title);
    places[index].subtitle = PhoneNotification::convertToDisplayText(subtitle);
    return true;
}

void RecentPlaces::receiveRouteFailure(const uint8_t *bytes, size_t length, double nowSeconds) {
    std::string reason(reinterpret_cast<const char *>(bytes + 1), length > 1 ? length - 1 : 0);
    failureText = PhoneNotification::convertToDisplayText(reason);
    if (failureText.empty()) failureText = "The route did not start";
    failedAtSeconds = nowSeconds;
    isStarting = false;
}

void RecentPlaces::openList(double nowSeconds) {
    isListOpen = true;
    lastTouchAtSeconds = nowSeconds;
}

void RecentPlaces::choosePlace(size_t index, double nowSeconds) {
    isListOpen = false;
    if (index >= places.size()) return;
    hasPendingChoice = true;
    pendingChoice = static_cast<uint8_t>(index);
    isStarting = true;
    startingTitle = places[index].title;
    startedAtSeconds = nowSeconds;
    failedAtSeconds = -FAILURE_SECONDS;
}

bool RecentPlaces::takeChoice(uint8_t &index) {
    if (!hasPendingChoice) return false;
    hasPendingChoice = false;
    index = pendingChoice;
    return true;
}

bool RecentPlaces::hasFailed(double nowSeconds) const {
    if (nowSeconds - failedAtSeconds < FAILURE_SECONDS) return true;
    // No route and no failure from the app: it is not running (swiped away) or not connected.
    double waitedSeconds = nowSeconds - startedAtSeconds;
    return isStarting && waitedSeconds >= STARTING_SECONDS && waitedSeconds < STARTING_SECONDS + FAILURE_SECONDS;
}

std::string RecentPlaces::describeProgress(double nowSeconds) const {
    if (nowSeconds - failedAtSeconds < FAILURE_SECONDS) return failureText;
    if (!isStarting) return {};
    double waitedSeconds = nowSeconds - startedAtSeconds;
    if (waitedSeconds < STARTING_SECONDS) return "Starting: " + startingTitle;
    if (hasFailed(nowSeconds)) return "No answer: open NavCompanion";
    return {};
}

}  // namespace board
