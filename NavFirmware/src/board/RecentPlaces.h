// The app's last few destinations, which the rider opens on the home screen and taps to start navigating. The board
// keeps only their names: the app holds the coordinates and plans the route when told which row was tapped.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace board {

class RecentPlaces {
public:
    static constexpr size_t MAX_PLACES = 5;
    // The list closes by itself after this long without a touch.
    static constexpr double LIST_SECONDS = 10.0;
    // How long the board waits for the route after a tap before it says the app did not answer.
    static constexpr double STARTING_SECONDS = 30.0;
    // How long a failure stays on the home screen.
    static constexpr double FAILURE_SECONDS = 6.0;

    struct Place {
        std::string title;
        std::string subtitle;
    };

    // A RECENT_PLACE message: index u8, count u8, then the title, a 0 byte and the subtitle (UTF-8). Index 0 starts a
    // new list of `count` places; count 0 empties it. False (and nothing changes) when the message is malformed.
    bool receivePlace(const uint8_t *bytes, size_t length);
    // A ROUTE_FAILED message: the app's reason, UTF-8.
    void receiveRouteFailure(const uint8_t *bytes, size_t length, double nowSeconds);
    // A live packet arrived: the route is running, so the wait is over.
    void finishStarting() { isStarting = false; }

    const std::vector<Place> &listPlaces() const { return places; }
    bool isListShown(double nowSeconds) const { return isListOpen && nowSeconds - lastTouchAtSeconds < LIST_SECONDS; }
    void openList(double nowSeconds);
    void closeList() { isListOpen = false; }
    // A tap on row `index`: closes the list and queues the choice for the phone (the firmware takes it with takeChoice).
    void choosePlace(size_t index, double nowSeconds);
    bool takeChoice(uint8_t &index);
    // The home screen's line about the last choice ("Starting: ...", or why it did not start); empty when none.
    std::string describeProgress(double nowSeconds) const;
    // True while describeProgress reports a failure (drawn in a warning colour).
    bool hasFailed(double nowSeconds) const;

private:
    std::vector<Place> places;
    bool isListOpen = false;
    double lastTouchAtSeconds = 0;
    bool hasPendingChoice = false;
    uint8_t pendingChoice = 0;
    bool isStarting = false;
    std::string startingTitle;
    double startedAtSeconds = 0;
    std::string failureText;
    double failedAtSeconds = -FAILURE_SECONDS;
};

}  // namespace board
