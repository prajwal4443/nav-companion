#include "CallLog.h"

#include <algorithm>
#include <cstring>

namespace board {

namespace {

template <size_t Size>
void copyText(char (&field)[Size], const std::string &text) {
    size_t copiedLength = std::min(text.size(), Size - 1);
    std::memcpy(field, text.data(), copiedLength);
    field[copiedLength] = '\0';
}

}  // namespace

void CallLog::receiveCall(const PhoneNotification &notification, CallRecord::Kind kind, const std::string &positiveLabel,
                          const std::string &negativeLabel, double nowSeconds) {
    CallRecord record;
    record.uid = notification.uid;
    record.kind = kind;
    record.activeSinceSeconds = nowSeconds;
    record.hour = notification.hour;
    record.minute = notification.minute;
    // The Phone app puts the caller in the title; some calling apps leave it there empty.
    copyText(record.caller, notification.title[0] != '\0' ? std::string(notification.title) : std::string("Unknown caller"));
    if (std::strcmp(notification.appName, "Phone") != 0) copyText(record.appName, std::string(notification.appName));
    copyText(record.positiveLabel, PhoneNotification::convertToDisplayText(positiveLabel));
    copyText(record.negativeLabel, PhoneNotification::convertToDisplayText(negativeLabel));

    if (CallRecord *existing = findByUid(record.uid)) {  // re-sent (modified, or replayed on reconnect)
        record.id = existing->id;
        record.activeSinceSeconds = existing->activeSinceSeconds;
        *existing = record;
        return;
    }
    if (kind != CallRecord::Kind::RINGING && callCount > 0) {
        CallRecord &latest = calls[0];
        bool isSameRing = (latest.kind == CallRecord::Kind::RINGING || latest.kind == CallRecord::Kind::INCOMING) &&
                          std::strcmp(latest.caller, record.caller) == 0;
        if (isSameRing) {
            record.id = latest.id;
            latest = record;
            return;
        }
    }
    record.id = nextId++;
    insertFirst(record);
}

void CallLog::removeCall(uint32_t uid) {
    CallRecord *record = findByUid(uid);
    if (record == nullptr) return;
    if (record->kind == CallRecord::Kind::RINGING || record->kind == CallRecord::Kind::ACTIVE) {
        record->kind = CallRecord::Kind::INCOMING;
    }
    record->uid = 0;
}

void CallLog::removeRecord(uint32_t id) {
    auto *found = std::find_if(calls.begin(), calls.begin() + callCount,
                               [id](const CallRecord &record) { return record.id == id; });
    if (found == calls.begin() + callCount) return;
    std::move(found + 1, calls.begin() + callCount, found);
    callCount--;
}

void CallLog::clearAll() {
    // A call still ringing or going on stays: its screen or bar is how the rider answers or ends it.
    size_t keptCount = 0;
    for (size_t index = 0; index < callCount; index++) {
        const CallRecord &record = calls[index];
        bool isLive = (record.kind == CallRecord::Kind::RINGING || record.kind == CallRecord::Kind::ACTIVE) && record.uid != 0;
        if (isLive) calls[keptCount++] = record;
    }
    callCount = keptCount;
}

const CallRecord *CallLog::findRecord(uint32_t id) const {
    for (size_t index = 0; index < callCount; index++) {
        if (calls[index].id == id) return &calls[index];
    }
    return nullptr;
}

const CallRecord *CallLog::findRinging() const {
    for (size_t index = 0; index < callCount; index++) {
        const CallRecord &record = calls[index];
        if (record.kind == CallRecord::Kind::RINGING && record.uid != 0 && record.uid != dismissedRingingUid) {
            return &record;
        }
    }
    return nullptr;
}

const CallRecord *CallLog::findActive() const {
    for (size_t index = 0; index < callCount; index++) {
        const CallRecord &record = calls[index];
        if (record.kind == CallRecord::Kind::ACTIVE && record.uid != 0 && record.uid != dismissedActiveUid) return &record;
    }
    return nullptr;
}

void CallLog::dismissActive() {
    if (const CallRecord *active = findActive()) dismissedActiveUid = active->uid;
}

void CallLog::dismissRinging() {
    if (const CallRecord *ringing = findRinging()) dismissedRingingUid = ringing->uid;
}

void CallLog::requestAction(uint32_t uid, bool isPositive) {
    if (uid == 0) return;
    pendingAction = {uid, isPositive};
    hasPendingAction = true;
    // Answering or declining ends the ringing screen at once; the phone's removal confirms it.
    if (CallRecord *record = findByUid(uid); record != nullptr && record->kind == CallRecord::Kind::RINGING) {
        dismissedRingingUid = uid;
    }
}

bool CallLog::takeAction(CallAction &action) {
    if (!hasPendingAction) return false;
    action = pendingAction;
    hasPendingAction = false;
    return true;
}

CallRecord *CallLog::findByUid(uint32_t uid) {
    if (uid == 0) return nullptr;
    for (size_t index = 0; index < callCount; index++) {
        if (calls[index].uid == uid) return &calls[index];
    }
    return nullptr;
}

void CallLog::insertFirst(const CallRecord &record) {
    size_t keptCount = std::min(callCount, CAPACITY - 1);
    std::move_backward(calls.begin(), calls.begin() + keptCount, calls.begin() + keptCount + 1);
    calls[0] = record;
    callCount = keptCount + 1;
}

}  // namespace board
