// An iPhone notification mirrored to the board (the firmware reads them from iOS's Apple Notification Center
// Service), with the text cleaned up for the board's ASCII-only fonts.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace board {

// Fixed-size text fields: the board keeps a handful of these for the whole run, so they never fragment the heap.
struct PhoneNotification {
    static constexpr size_t APP_NAME_BYTES = 20;
    static constexpr size_t TITLE_BYTES = 40;
    static constexpr size_t MESSAGE_BYTES = 161;

    uint32_t uid = 0;     // iOS's id, to drop it when the phone removes it
    bool isCall = false;  // an incoming call keeps its banner until the phone removes it (answered, declined, missed)
    int8_t hour = -1;     // when it arrived, in the phone's time; -1 when iOS gave no date
    int8_t minute = 0;
    char appName[APP_NAME_BYTES] = {};
    char title[TITLE_BYTES] = {};
    char message[MESSAGE_BYTES] = {};

    // The text fields as iOS sends them (UTF-8); `ancsDate` as "yyyyMMdd'T'HHmmSS". The subtitle (a mail's subject,
    // a group's name) leads the message, or stands in for a missing title. With no text at all (an app locked with
    // Face ID hides it) the message says "New notification", so the banner still names the app.
    static PhoneNotification buildNotification(uint32_t uid, bool isCall, const std::string &bundleIdentifier,
                                               const std::string &title, const std::string &subtitle,
                                               const std::string &message, const std::string &ancsDate);
    // A short name for well-known apps ("net.whatsapp.WhatsApp" -> "WhatsApp"), else the identifier's last part.
    static std::string lookupAppName(const std::string &bundleIdentifier);
    // Printable ASCII only: common typographic marks become their ASCII look-alikes, other non-ASCII characters
    // (emoji, non-Latin scripts) are dropped, and runs of whitespace become one space.
    static std::string convertToDisplayText(const std::string &utf8Text);
};

}  // namespace board
