#include "MediaPlayer.h"

#include <cstdlib>

#include "PhoneNotification.h"

namespace board {

void MediaPlayer::receiveAttribute(uint8_t entity, uint8_t attribute, const std::string &value, double nowSeconds) {
    if (entity == AmsId::ENTITY_PLAYER && attribute == AmsId::PLAYER_NAME) {
        playerName = PhoneNotification::convertToDisplayText(value);
        // An empty name means no app is playing any more.
        if (playerName.empty()) clearPlayer();
        return;
    }
    if (entity == AmsId::ENTITY_PLAYER && attribute == AmsId::PLAYER_PLAYBACK_INFO) {
        // "PlaybackState,PlaybackRate,ElapsedTime": state 0 paused, 1 playing, 2 rewinding, 3 fast-forwarding.
        const char *text = value.c_str();
        char *rest = nullptr;
        long state = std::strtol(text, &rest, 10);
        double rate = *rest == ',' ? std::strtod(rest + 1, &rest) : 0;
        double elapsed = *rest == ',' ? std::strtod(rest + 1, &rest) : 0;
        isPlayingNow = state == 1;
        playbackRate = state == 0 ? 0 : rate;
        elapsedAtUpdateSeconds = elapsed;
        elapsedUpdatedAtSeconds = nowSeconds;
        return;
    }
    if (entity != AmsId::ENTITY_TRACK) return;
    if (attribute == AmsId::TRACK_TITLE) {
        std::string newTitle = PhoneNotification::convertToDisplayText(value);
        // A new track puts the bar up for a moment, so the rider sees what started.
        if (!newTitle.empty() && newTitle != title) showBar(nowSeconds);
        title = newTitle;
    } else if (attribute == AmsId::TRACK_ARTIST) {
        artist = PhoneNotification::convertToDisplayText(value);
    } else if (attribute == AmsId::TRACK_DURATION) {
        trackDurationSeconds = std::strtod(value.c_str(), nullptr);
    }
}

void MediaPlayer::receiveAvailableCommands(const uint8_t *commandIds, size_t count) {
    hasCommandList = true;
    availableCommandMask = 0;
    for (size_t index = 0; index < count; index++) {
        if (commandIds[index] < 32) availableCommandMask |= 1u << commandIds[index];
    }
}

void MediaPlayer::clearPlayer() {
    title.clear();
    artist.clear();
    playerName.clear();
    isPlayingNow = false;
    playbackRate = 0;
    trackDurationSeconds = 0;
    hasCommandList = false;
    availableCommandMask = 0;
    barShownUntilSeconds = 0;
    hasPendingCommand = false;
}

bool MediaPlayer::isCommandAvailable(uint8_t commandId) const {
    return !hasCommandList || (commandId < 32 && (availableCommandMask & (1u << commandId)) != 0);
}

double MediaPlayer::calculateElapsedSeconds(double nowSeconds) const {
    double elapsed = elapsedAtUpdateSeconds + (nowSeconds - elapsedUpdatedAtSeconds) * playbackRate;
    if (elapsed < 0) return 0;
    return trackDurationSeconds > 0 && elapsed > trackDurationSeconds ? trackDurationSeconds : elapsed;
}

void MediaPlayer::requestCommand(uint8_t commandId, double nowSeconds) {
    if (!isCommandAvailable(commandId)) return;
    pendingCommand = commandId;
    hasPendingCommand = true;
    if (commandId == AmsId::COMMAND_TOGGLE_PLAY_PAUSE) {
        // Freeze or restart the progress where it is now, so it does not jump while waiting for iOS.
        elapsedAtUpdateSeconds = calculateElapsedSeconds(nowSeconds);
        elapsedUpdatedAtSeconds = nowSeconds;
        isPlayingNow = !isPlayingNow;
        playbackRate = isPlayingNow ? 1 : 0;
    }
}

bool MediaPlayer::takeCommand(uint8_t &commandId) {
    if (!hasPendingCommand) return false;
    hasPendingCommand = false;
    commandId = pendingCommand;
    return true;
}

}  // namespace board
