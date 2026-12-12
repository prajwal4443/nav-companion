#include "PhoneNotification.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <utility>

namespace board {

namespace {

// Decodes the UTF-8 code point at `position` and advances past it; malformed bytes decode as U+FFFD one at a time.
uint32_t readCodePoint(const std::string &text, size_t &position) {
    uint8_t lead = static_cast<uint8_t>(text[position]);
    if (lead < 0x80) {
        position++;
        return lead;
    }
    int continuationCount = (lead >> 5) == 0x6 ? 1 : (lead >> 4) == 0xE ? 2 : (lead >> 3) == 0x1E ? 3 : 0;
    if (continuationCount == 0 || position + continuationCount >= text.size()) {
        position++;
        return 0xFFFD;
    }
    uint32_t codePoint = lead & (0x3F >> continuationCount);
    for (int index = 1; index <= continuationCount; index++) {
        uint8_t continuation = static_cast<uint8_t>(text[position + index]);
        if ((continuation & 0xC0) != 0x80) {
            position++;
            return 0xFFFD;
        }
        codePoint = (codePoint << 6) | (continuation & 0x3F);
    }
    position += continuationCount + 1;
    return codePoint;
}

// The ASCII stand-in for a non-ASCII character, or empty to drop it.
std::string lookupAsciiLookAlike(uint32_t codePoint) {
    switch (codePoint) {
        case 0x2018: case 0x2019: case 0x201B: case 0x2032: return "'";
        case 0x201C: case 0x201D: case 0x201F: case 0x2033: return "\"";
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: return "-";
        case 0x2026: return "...";
        case 0x2022: case 0x00B7: return "*";
        case 0x00A0: case 0x2007: case 0x202F: return " ";
        case 0x20B9: return "Rs";
        default: break;
    }
    // Latin-1 letters lose their accents (U+00C0...U+00FF, one ASCII letter each).
    static const char *const LATIN1_LETTERS = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    if (codePoint >= 0xC0 && codePoint <= 0xFF) return std::string(1, LATIN1_LETTERS[codePoint - 0xC0]);
    return "";
}

}  // namespace

namespace {

// Copies `text` into a fixed field, cut to fit and always terminated.
template <size_t FieldBytes>
void copyText(char (&field)[FieldBytes], const std::string &text) {
    size_t copiedLength = std::min(text.size(), FieldBytes - 1);
    std::memcpy(field, text.data(), copiedLength);
    field[copiedLength] = '\0';
}

}  // namespace

PhoneNotification PhoneNotification::buildNotification(uint32_t uid, bool isCall, const std::string &bundleIdentifier,
                                                       const std::string &title, const std::string &subtitle,
                                                       const std::string &message, const std::string &ancsDate) {
    PhoneNotification notification;
    notification.uid = uid;
    notification.isCall = isCall;
    copyText(notification.appName, lookupAppName(bundleIdentifier));
    std::string displayTitle = convertToDisplayText(title);
    std::string displaySubtitle = convertToDisplayText(subtitle);
    std::string displayMessage = convertToDisplayText(message);
    if (displayTitle.empty()) {
        displayTitle = displaySubtitle;
    } else if (!displaySubtitle.empty()) {
        displayMessage = displayMessage.empty() ? displaySubtitle : displaySubtitle + ": " + displayMessage;
    }
    if (displayTitle.empty() && displayMessage.empty()) displayMessage = "New notification";
    copyText(notification.title, displayTitle);
    copyText(notification.message, displayMessage);
    // "yyyyMMdd'T'HHmmSS": the hour and minute are at 9...12.
    bool isDate = ancsDate.size() >= 13 && ancsDate[8] == 'T';
    for (size_t index = 9; isDate && index < 13; index++) isDate = ancsDate[index] >= '0' && ancsDate[index] <= '9';
    if (isDate) {
        int hour = (ancsDate[9] - '0') * 10 + (ancsDate[10] - '0');
        int minute = (ancsDate[11] - '0') * 10 + (ancsDate[12] - '0');
        if (hour < 24 && minute < 60) {
            notification.hour = static_cast<int8_t>(hour);
            notification.minute = static_cast<int8_t>(minute);
        }
    }
    return notification;
}

std::string PhoneNotification::lookupAppName(const std::string &bundleIdentifier) {
    // In step with the iPhone app's NotificationAppCatalog.
    static const std::pair<const char *, const char *> KNOWN_APPS[] = {
        {"com.apple.mobilephone", "Phone"}, {"com.apple.MobileSMS", "Messages"}, {"com.apple.facetime", "FaceTime"},
        {"com.apple.mobilemail", "Mail"}, {"com.apple.mobilecal", "Calendar"}, {"com.apple.reminders", "Reminders"},
        {"com.apple.mobiletimer", "Clock"}, {"com.apple.Passbook", "Wallet"}, {"com.apple.findmy", "Find My"},
        {"com.apple.Health", "Health"}, {"com.apple.Home", "Home"},
        {"net.whatsapp.WhatsApp", "WhatsApp"}, {"net.whatsapp.WhatsAppSMB", "WhatsApp Business"},
        {"ph.telegra.Telegraph", "Telegram"}, {"org.whispersystems.signal", "Signal"},
        {"com.burbn.instagram", "Instagram"}, {"com.facebook.Facebook", "Facebook"},
        {"com.facebook.Messenger", "Messenger"}, {"com.atebits.Tweetie2", "X"}, {"com.linkedin.LinkedIn", "LinkedIn"},
        {"com.toyopagroup.picaboo", "Snapchat"}, {"com.reddit.Reddit", "Reddit"}, {"com.hammerandchisel.discord", "Discord"},
        {"com.google.Gmail", "Gmail"}, {"com.microsoft.Office.Outlook", "Outlook"}, {"com.google.calendar", "Google Calendar"},
        {"com.tinyspeck.chatlyio", "Slack"}, {"com.microsoft.skype.teams", "Teams"}, {"us.zoom.videomeetings", "Zoom"},
        {"com.google.ios.youtube", "YouTube"}, {"com.spotify.client", "Spotify"}, {"com.netflix.Netflix", "Netflix"},
        {"com.google.Maps", "Google Maps"}, {"com.ubercab.UberClient", "Uber"}, {"com.amazon.Amazon", "Amazon"},
        {"com.phonepe.PhonePeApp", "PhonePe"}, {"com.google.paisa", "Google Pay"}, {"com.one97.paytm", "Paytm"},
        {"com.truesoftware.TrueCallerOther", "Truecaller"},
        {"com.appflipkart.flipkart", "Flipkart"}, {"bike.rapido.customer", "Rapido"},
        {"com.urbanclap.customer", "Urban Company"}, {"com.bigbasket.mobileapp", "bigbasket"},
        {"com.qatarairways.qrmobile", "Qatar Airways"}, {"finance.global.travel.niyo", "Niyo"},
    };
    for (const auto &[identifier, name] : KNOWN_APPS) {
        if (bundleIdentifier == identifier) return name;
    }
    // Otherwise the last part that is not a generic word ("bike.rapido.customer" -> "Rapido"), capitalised.
    static const char *const GENERIC_PARTS[] = {"customer", "mobileapp", "app", "ios", "iphone", "mobile", "client",
                                                "consumer", "user", "prod", "release"};
    std::string name;
    size_t partEnd = bundleIdentifier.size();
    while (partEnd > 0) {
        size_t partStart = bundleIdentifier.rfind('.', partEnd - 1);
        partStart = partStart == std::string::npos ? 0 : partStart + 1;
        std::string part = bundleIdentifier.substr(partStart, partEnd - partStart);
        std::string lowerPart = part;
        for (char &character : lowerPart) character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        bool isGeneric = false;
        for (const char *generic : GENERIC_PARTS) isGeneric = isGeneric || lowerPart == generic;
        if (name.empty()) name = part;  // the last part, if every part is generic
        if (!isGeneric && !part.empty()) {
            name = part;
            break;
        }
        if (partStart == 0) break;
        partEnd = partStart - 1;
    }
    if (!name.empty()) name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
    return convertToDisplayText(name);
}

std::string PhoneNotification::convertToDisplayText(const std::string &utf8Text) {
    std::string displayText;
    bool isPendingSpace = false;
    size_t position = 0;
    while (position < utf8Text.size()) {
        uint32_t codePoint = readCodePoint(utf8Text, position);
        std::string piece;
        if (codePoint == '\t' || codePoint == '\n' || codePoint == '\r') {
            piece = " ";
        } else if (codePoint >= 0x20 && codePoint < 0x7F) {
            piece = std::string(1, static_cast<char>(codePoint));
        } else {
            piece = lookupAsciiLookAlike(codePoint);
        }
        if (piece == " ") {
            isPendingSpace = !displayText.empty();
            continue;
        }
        if (piece.empty()) continue;
        if (isPendingSpace) displayText += ' ';
        isPendingSpace = false;
        displayText += piece;
    }
    return displayText;
}

}  // namespace board
