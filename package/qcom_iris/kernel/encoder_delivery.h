// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// Outcome bookkeeping for encoder Eemt receipts (see VtHost.cpp "The encoder").
// A terminal Eemt attempt is kept separate from frame retirement: every outcome
// retires the frame out of the bounded ring, while only Delivered leaves the
// session healthy. Unknown never permits a resend because bytes may already
// have reached the guest (or a partial chunk stream may have).
#ifndef QCOM_IRIS_ENCODER_DELIVERY_H
#define QCOM_IRIS_ENCODER_DELIVERY_H

#include <stdint.h>

namespace encoder_delivery {

enum class Notice : uint8_t {
    Delivered = 0,   // final receipt ACK err == 0; receipt may report a dropped frame
    NotSent = 1,     // local failure before transport accepted any Eemt byte
    Rejected = 2,    // final Eemt acknowledged with a non-zero err
    Unknown = 3,     // transport accepted bytes (or partial pieces), completion unconfirmed
};

constexpr int32_t ParameterError = -12902;
constexpr int32_t InvalidSessionError = -12903;
constexpr int32_t AllocationError = -12904;
constexpr int32_t MalfunctionError = -12911;

struct Outcome {
    Notice notice = Notice::NotSent;
    int32_t frameError = 0;   // error to report to the guest for this frame if not Delivered

    bool delivered() const { return notice == Notice::Delivered; }
};

inline Outcome notSent(int32_t error) {
    return {Notice::NotSent, error ? error : MalfunctionError};
}

inline Outcome unknown() {
    return {Notice::Unknown, MalfunctionError};
}

// acceptedByTransport: at least one Eemt piece returned true from send.
// replied/replyError: the guest answered the final FlagHostRequest Eemt.
// A final send refusal after an accepted piece remains Unknown, not NotSent.
inline Outcome finalResult(bool acceptedByTransport, bool replied, int32_t replyError) {
    if (!acceptedByTransport) return notSent(MalfunctionError);
    if (!replied) return unknown();
    if (replyError) return {Notice::Rejected, MalfunctionError};
    return {Notice::Delivered, 0};
}

// Only a payload that never reached the transport may be followed by one small
// error receipt; Unknown/Rejected must not be resent as another notification.
inline bool canSendErrorFallback(Notice notice) {
    return notice == Notice::NotSent;
}

// Record a terminal notification result. The frame is retired independently by
// the caller for every outcome, including Unknown.
inline bool recordNotice(int32_t &sessionError, const Outcome &outcome) {
    if (outcome.notice == Notice::Delivered) return false;
    if (!sessionError) sessionError = outcome.frameError ? outcome.frameError : MalfunctionError;
    return true;
}

}  // namespace encoder_delivery

#endif  // QCOM_IRIS_ENCODER_DELIVERY_H
