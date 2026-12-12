// What the phone is playing, from Apple's Media Service (AMS), and the board's music buttons. The firmware passes
// AMS attribute values in as iOS sent them; the IDs below are Apple's (AMS specification, appendix tables A-1 to A-8).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace board {

namespace AmsId {
// Entities.
constexpr uint8_t ENTITY_PLAYER = 0;
constexpr uint8_t ENTITY_TRACK = 2;
// Player attributes: the app's name, "state,rate,elapsed" (PlaybackInfo).
constexpr uint8_t PLAYER_NAME = 0;
constexpr uint8_t PLAYER_PLAYBACK_INFO = 1;
// Track attributes.
constexpr uint8_t TRACK_ARTIST = 0;
constexpr uint8_t TRACK_TITLE = 2;
constexpr uint8_t TRACK_DURATION = 3;
// Remote commands the board uses.
constexpr uint8_t COMMAND_TOGGLE_PLAY_PAUSE = 2;
constexpr uint8_t COMMAND_NEXT_TRACK = 3;
constexpr uint8_t COMMAND_PREVIOUS_TRACK = 4;
}  // namespace AmsId

class MediaPlayer {
public:
    // How long the music bar stays over the ETA strip during navigation after a new track or a touch.
    static constexpr double BAR_SECONDS = 8.0;

    // An AMS entity update: `value` is UTF-8 as iOS sent it (cut to fit by the firmware).
    void receiveAttribute(uint8_t entity, uint8_t attribute, const std::string &value, double nowSeconds);
    // The remote commands the playing app supports now (AMS Remote Command notification: one ID per byte).
    void receiveAvailableCommands(const uint8_t *commandIds, size_t count);
    // The phone left: nothing is playing as far as the board knows.
    void clearPlayer();

    bool hasTrack() const { return !title.empty(); }
    bool isPlaying() const { return isPlayingNow; }
    // Before iOS has listed the commands, every button is offered.
    bool isCommandAvailable(uint8_t commandId) const;
    // Where the track is now: AMS sends the elapsed time with each PlaybackInfo, the board moves it on at the rate.
    double calculateElapsedSeconds(double nowSeconds) const;
    double durationSeconds() const { return trackDurationSeconds; }
    const std::string &trackTitle() const { return title; }
    const std::string &trackArtist() const { return artist; }
    const std::string &appName() const { return playerName; }

    bool isBarShown(double nowSeconds) const { return hasTrack() && nowSeconds < barShownUntilSeconds; }
    void showBar(double nowSeconds) { barShownUntilSeconds = nowSeconds + BAR_SECONDS; }
    void hideBar() { barShownUntilSeconds = 0; }

    // A button press: queued for the phone (the firmware takes it with takeCommand). Play/pause flips the shown
    // state at once; iOS's next PlaybackInfo confirms or corrects it.
    void requestCommand(uint8_t commandId, double nowSeconds);
    bool takeCommand(uint8_t &commandId);

private:
    std::string title;
    std::string artist;
    std::string playerName;
    bool isPlayingNow = false;
    double playbackRate = 0;
    double elapsedAtUpdateSeconds = 0;
    double elapsedUpdatedAtSeconds = 0;
    double trackDurationSeconds = 0;
    bool hasCommandList = false;
    uint32_t availableCommandMask = 0;
    double barShownUntilSeconds = 0;
    bool hasPendingCommand = false;
    uint8_t pendingCommand = 0;
};

}  // namespace board
