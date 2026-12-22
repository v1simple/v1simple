// Alert Persistence Module - Implementation
// Handles V1 radar alert display state and persistence

#include "alert_persistence_module.h"

// ============================================================================
// Alert Persistence - shows last alert briefly after V1 clears it
// ============================================================================

void AlertPersistenceModule::setPersistedAlert(const AlertData& alert) {
    persistedAlert_ = alert;
    alertPersistenceActive_ = false;
    alertClearedTime_ = 0;
}

void AlertPersistenceModule::startPersistence(unsigned long now) {
    // Repeated calls must not extend the hold.
    if (!persistedAlert_.isValid || alertPersistenceActive_) {
        return;
    }
    alertClearedTime_ = now;
    alertPersistenceActive_ = true;
}

void AlertPersistenceModule::clearPersistence() {
    persistedAlert_ = AlertData();
    alertPersistenceActive_ = false;
    alertClearedTime_ = 0;
}

bool AlertPersistenceModule::shouldShowPersisted(unsigned long now, unsigned long persistMs) const {
    return alertPersistenceActive_ && static_cast<uint32_t>(now - alertClearedTime_) < persistMs;
}
