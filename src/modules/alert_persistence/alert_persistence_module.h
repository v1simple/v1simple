#pragma once

#include "packet_parser.h"

// Keep the last radar alert on screen briefly after the V1 clears it.
class AlertPersistenceModule {
  public:
    void setPersistedAlert(const AlertData& alert);
    void startPersistence(unsigned long now);
    void clearPersistence();
    bool shouldShowPersisted(unsigned long now, unsigned long persistMs) const;
    const AlertData& getPersistedAlert() const { return persistedAlert_; }
    bool isPersistenceActive() const { return alertPersistenceActive_; }

  private:
    AlertData persistedAlert_;
    unsigned long alertClearedTime_ = 0;
    bool alertPersistenceActive_ = false;
};
