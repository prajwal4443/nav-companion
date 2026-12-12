// The board's record of phone calls, built from the iPhone's call notifications (iOS gives accessories no call
// history): the last few incoming and missed calls seen while connected, the call ringing now, and the buttons the
// rider pressed on the board (Answer, Decline, Call back) waiting to go to the phone. Plain C++, driven by the frame
// builder.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "PhoneNotification.h"

namespace board {

struct CallRecord {
    // ACTIVE: answered and going on (iOS posts it as a separate notification once the call is picked up).
    enum class Kind : uint8_t { RINGING, ACTIVE, INCOMING, MISSED };
    static constexpr size_t LABEL_BYTES = 16;

    uint32_t id = 0;   // the board's own, stable while the record lasts
    uint32_t uid = 0;  // the phone's notification, 0 once the phone removed it (no buttons then)
    Kind kind = Kind::INCOMING;
    int8_t hour = -1;  // in the phone's time; -1 when iOS gave no date
    int8_t minute = 0;
    double activeSinceSeconds = 0;  // board clock, for the call timer (ACTIVE only)
    char caller[PhoneNotification::TITLE_BYTES] = {};
    // The calling app ("WhatsApp"); empty for the Phone app's own calls.
    char appName[PhoneNotification::APP_NAME_BYTES] = {};
    // The buttons iOS offers while the notification is on the phone: Answer / Decline when ringing, maybe End during a
    // call or Call back on a missed call. Empty label = no such button.
    char positiveLabel[LABEL_BYTES] = {};
    char negativeLabel[LABEL_BYTES] = {};

    bool hasPositiveAction() const { return uid != 0 && positiveLabel[0] != '\0'; }
    bool hasNegativeAction() const { return uid != 0 && negativeLabel[0] != '\0'; }
};

// A button pressed on the board, for the firmware to send to the phone.
struct CallAction {
    uint32_t uid = 0;
    bool isPositive = false;
};

class CallLog {
public:
    static constexpr size_t CAPACITY = 5;

    // A call notification (ringing, active or missed: `kind`) added or re-sent. An active or missed call right after
    // the same caller's ring turns that record into it instead of adding a second.
    void receiveCall(const PhoneNotification &notification, CallRecord::Kind kind, const std::string &positiveLabel,
                     const std::string &negativeLabel, double nowSeconds);
    // The phone removed the notification: a ring that ends was answered, declined or hung up (iOS does not say
    // which) and an active call has ended, so both stay as "Incoming"; any record loses its buttons.
    void removeCall(uint32_t uid);
    void removeRecord(uint32_t id);
    void clearAll();

    size_t countCalls() const { return callCount; }
    // Newest first.
    const CallRecord &lookupCall(size_t index) const { return calls[index]; }
    const CallRecord *findRecord(uint32_t id) const;
    // The call ringing now, unless the rider put its screen away.
    const CallRecord *findRinging() const;
    void dismissRinging();
    // The call going on now, unless the rider put its bar away.
    const CallRecord *findActive() const;
    void dismissActive();

    void requestAction(uint32_t uid, bool isPositive);
    bool takeAction(CallAction &action);

private:
    std::array<CallRecord, CAPACITY> calls;
    size_t callCount = 0;
    uint32_t nextId = 1;
    uint32_t dismissedRingingUid = 0;
    uint32_t dismissedActiveUid = 0;
    CallAction pendingAction;
    bool hasPendingAction = false;

    CallRecord *findByUid(uint32_t uid);
    void insertFirst(const CallRecord &record);
};

}  // namespace board
