#include "client_scan_grant.h"

#include "obd_ble_client.h"
#include "ble_bond_backup_store.h"

#if !defined(UNIT_TEST) || defined(V1_LINKED_TEST_OBD_BLE_CLIENT)

#include <Arduino.h>
#include <cstring>

// NimBLE's BLE controller resolves ALL scanned addresses against stored IRKs
// (resolving list populated from V1 bonds). A 24-bit AES hash false-positive
// can replace the OBDLink CX address with a zeroed identity address. Disable
// controller-level address resolution during OBD scans and re-enable afterward.
// ble_hs_pvcy_set_resolve_enabled is compiled when BLE_HOST_BASED_PRIVACY==0
// (ESP32-S3 with controller-based privacy).
#ifndef UNIT_TEST
extern "C" {
int ble_hs_pvcy_set_resolve_enabled(int enable);
#include "nimble/nimble/host/include/host/ble_hs.h"
}
#else
extern "C" int ble_hs_pvcy_set_resolve_enabled(int enable);
#endif

#include "obd_runtime_module.h"
#include "obd_scan_policy.h"

namespace {

struct AdapterProfile {
    obd::Adapter adapter;
    NimBLEUUID service;
    NimBLEUUID notify;
    NimBLEUUID write;
};

const AdapterProfile kProfiles[] = {
    {obd::Adapter::Cx, NimBLEUUID("FFF0"), NimBLEUUID("FFF1"), NimBLEUUID("FFF2")},
    {obd::Adapter::FdPlus, NimBLEUUID("18F0"), NimBLEUUID("2AF0"), NimBLEUUID("2AF1")},
};
const NimBLEUUID kNotifyCccd("2902");

bool hasNotifyCccd(NimBLERemoteCharacteristic* characteristic) {
    // NimBLE subscribe() can return true even when the peer has no CCCD.
    for (auto* descriptor : characteristic->getDescriptors(false)) {
        if (descriptor->getUUID() == kNotifyCccd) return true;
    }
    return false;
}

} // namespace

void ObdScanCallback::configure(ObdRuntimeModule* parent, int8_t minRssi) {
    parent_ = parent;
    minRssi_ = minRssi;
}

void ObdScanCallback::onResult(const NimBLEAdvertisedDevice* device) {
    if (!device || !parent_ || !device->haveName())
        return;

    const std::string name = device->getName();
    if (name.find('\0') != std::string::npos || obd::adapterForName(name.c_str()) == obd::Adapter::Unknown) {
        return;
    }

    const int rssi = device->getRSSI();
    if (rssi < minRssi_) {
        return;
    }

    const NimBLEAddress& addr = device->getAddress();
    if (addr.isNull()) {
        return; // Identity resolution produced a null address — skip
    }

    // NimBLE may return identity types (PUBLIC_ID=2, RANDOM_ID=3) when it
    // resolves an RPA via a stored IRK.  The connect API only accepts
    // PUBLIC(0) or RANDOM(1), so strip the identity bit.
    uint8_t addrType = addr.getType();
    if (addrType >= 2) {
        addrType = addrType & 0x01; // PUBLIC_ID→PUBLIC, RANDOM_ID→RANDOM
    }

    discoveryHost().offer(scanToken_,addr.toString().c_str(),addrType,name.c_str(),rssi);
}
void ObdScanCallback::onScanEnd(const NimBLEScanResults&,int reason) {
    if (reason==BLE_HS_ENOTSYNCED) discoveryHost().hostLost(scanToken_);
    else discoveryHost().ended(scanToken_,reason==0);
}
bool ObdScanCallback::bindOnHost(ScanToken token, ObdRuntimeModule* parent,int8_t minRssi) {
    if (!parent || token.owner!=RadioOwner::Obd || !discoveryHost().acquire(token,this,
        [](void* c,ScanToken t,const CopiedTarget* p){ static_cast<ObdScanCallback*>(c)->publishOnHost(t,p); })) return false;
    scanToken_=token;
    configure(parent,minRssi);

    return true;
}
void ObdScanCallback::publishOnHost(ScanToken token,const CopiedTarget* target) {
    if (target && scanToken_.matches(token) && obdClientGrant().offer(token,target->address,target->addressType))
        parent_->onDeviceFound(target->name,target->address,target->rssi,target->addressType,token.attempt,token.controller);
}

void ObdClientCallback::configure(ObdBleClient* owner, ObdRuntimeModule* parent) {
    owner_ = owner;
    parent_ = parent;
}

void ObdClientCallback::onConnect(NimBLEClient* client) {
    obdClientGrant().terminal(obdClientGrant().capture(client));
    if (owner_) {
        owner_->handleConnected();
    }
}

void ObdClientCallback::onConnectFail(NimBLEClient* client, int reason) {
    obdClientGrant().terminal(obdClientGrant().capture(client));
    if (owner_) {
        owner_->handleDisconnected(reason);
    }
    if (parent_) {
        parent_->onBleDisconnect(reason);
    }
}

void ObdClientCallback::onDisconnect(NimBLEClient* client, int reason) {
    obdClientGrant().terminal(obdClientGrant().capture(client));
    if (owner_) {
        owner_->handleDisconnected(reason);
    }
    if (parent_) {
        parent_->onBleDisconnect(reason);
    }
}

void ObdClientCallback::onAuthenticationComplete(NimBLEConnInfo& connInfo) {
    if (owner_) {
        owner_->handleAuthenticationComplete(connInfo);
    }
}

void ObdClientCallback::onIdentity(NimBLEConnInfo& connInfo) {
    if (owner_) {
        owner_->handleIdentityResolved(connInfo);
    }
}

void ObdBleClient::clearLinkState(bool clearErrors) {
    connectPending_.store(false, std::memory_order_release);
    securityReady_.store(false, std::memory_order_release);
    encrypted_.store(false, std::memory_order_release);
    bonded_.store(false, std::memory_order_release);
    authenticated_.store(false, std::memory_order_release);
    if (clearErrors) {
        lastBleError_.store(0, std::memory_order_release);
        lastSecurityError_.store(0, std::memory_order_release);
    }
}

void ObdBleClient::clearCharacteristicHandles() {
    pTxChar_ = nullptr;
    pRxChar_ = nullptr;
}

void ObdBleClient::serviceDeferredLinkState() {
    uint32_t generation = 0;
    int reason = 0;
    if (linkDownFence_.consume(generation, reason)) {
        (void)generation;
        (void)reason;
        clearCharacteristicHandles();
    }
}

void ObdBleClient::syncSecurityStateFromConnInfo() {
    if (!pClient_ || !pClient_->isConnected()) {
        return;
    }

    NimBLEConnInfo info = pClient_->getConnInfo();
    const bool encrypted = info.isEncrypted();
    encrypted_.store(encrypted, std::memory_order_release);
    bonded_.store(info.isBonded(), std::memory_order_release);
    authenticated_.store(info.isAuthenticated(), std::memory_order_release);
    if (encrypted) {
        securityReady_.store(true, std::memory_order_release);
        lastSecurityError_.store(0, std::memory_order_release);
    }
}

void ObdBleClient::handleConnected() {
    connectPending_.store(false, std::memory_order_release);
    lastBleError_.store(0, std::memory_order_release);
    securityReady_.store(false, std::memory_order_release);
    encrypted_.store(false, std::memory_order_release);
    bonded_.store(false, std::memory_order_release);
    authenticated_.store(false, std::memory_order_release);
    syncSecurityStateFromConnInfo();
}

void ObdBleClient::handleDisconnected(int reason) {
    lastBleError_.store(reason, std::memory_order_release);
    clearLinkState(false);
    const uint32_t generation = activeLinkGeneration_.load(std::memory_order_acquire);
    confirmedDownGeneration_.store(generation, std::memory_order_release);
    linkDownFence_.publish(generation, reason);
}

void ObdBleClient::handleAuthenticationComplete(const NimBLEConnInfo& connInfo) {
    const bool encrypted = connInfo.isEncrypted();
    encrypted_.store(encrypted, std::memory_order_release);
    bonded_.store(connInfo.isBonded(), std::memory_order_release);
    authenticated_.store(connInfo.isAuthenticated(), std::memory_order_release);
    securityReady_.store(encrypted, std::memory_order_release);
    if (encrypted) {
        lastBleError_.store(0, std::memory_order_release);
        lastSecurityError_.store(0, std::memory_order_release);
    } else {
        lastSecurityError_.store(lastBleError_.load(std::memory_order_acquire), std::memory_order_release);
    }
}

void ObdBleClient::handleIdentityResolved(const NimBLEConnInfo& connInfo) {
    bonded_.store(connInfo.isBonded(), std::memory_order_release);
    authenticated_.store(connInfo.isAuthenticated(), std::memory_order_release);
    const bool encrypted = connInfo.isEncrypted();
    encrypted_.store(encrypted, std::memory_order_release);
    if (encrypted) {
        securityReady_.store(true, std::memory_order_release);
    }
}

void ObdBleClient::init(ObdRuntimeModule* parent) {
    if (pClient_ != nullptr)
        return;

    pClient_ = NimBLEDevice::createClient();
    clientCallback_.configure(this, parent);
    pClient_->setClientCallbacks(&clientCallback_);
    // min=12 (15ms), max=40 (50ms): give the BLE 4.2 OBDLink CX room to
    // negotiate a comfortable interval.  Fixed min==max==12 caused connection
    // parameter update rejections when the CX requested a wider interval.
    pClient_->setConnectionParams(12, 40, 0, 400);
    pClient_->setConnectTimeout(obd::CONNECT_TIMEOUT_MS);
}

bool ObdBleClient::startScan(ObdRuntimeModule* parent, int8_t minRssi) {
    return scanCommands_.submit(RadioOwner::Obd,this,
        [](void* self,ScanToken t,void* p,int limit) {
            return static_cast<ObdBleClient*>(self)->startOnHost(t,static_cast<ObdRuntimeModule*>(p),limit);
        },parent,minRssi);
}
bool ObdBleClient::startOnHost(ScanToken token,ObdRuntimeModule* parent,int8_t minRssi) {
    NimBLEScan* pScan = NimBLEDevice::getScan();
    if (pScan->isScanning() || !scanCallback_.bindOnHost(token,parent,minRssi))
        return false;

    if (ble_hs_pvcy_set_resolve_enabled(0)!=0) {
        discoveryHost().ended(token,false);
        return false;
    }
    pScan->setScanCallbacks(&scanCallback_);
    pScan->setActiveScan(true);
    pScan->setInterval(100);
    pScan->setWindow(75);
    pScan->setMaxResults(0);
    pScan->setDuplicateFilter(false);

    const bool started = pScan->start(obd::SCAN_DURATION_MS, false, false);
    if (!started) {
        discoveryHost().ended(token,false);
    }
    return started;
}

void ObdBleClient::stopScan() {
    scanCommands_.cancel();
}

bool ObdBleClient::connect(const char* address, uint8_t addrType, uint32_t timeoutMs, bool preferCachedAttributes) {
    if (!pClient_ || !address || address[0] == '\0')
        return false;
    if (pClient_->isConnected())
        return true;

    serviceDeferredLinkState();
    clearCharacteristicHandles();
    clearLinkState(true);
    uint32_t generation = activeLinkGeneration_.load(std::memory_order_relaxed) + 1;
    if (generation == 0) {
        generation = 1;
    }
    activeLinkGeneration_.store(generation, std::memory_order_release);

    NimBLEAddress addr{std::string(address), addrType};
    pClient_->setConnectTimeout(timeoutMs);
    connectPending_.store(true, std::memory_order_release);
    // exchangeMTU=false: the global MTU is 517 (set for V1 BLE 5.x) which can
    // race with GATT discovery on the BLE 4.2 OBDLink CX.  OBD responses are
    // ~10 bytes so the default 23-byte ATT MTU is sufficient.
    const bool ok = pClient_->connect(addr, !preferCachedAttributes, true, false);
    if (!ok) {
        Serial.println("[OBD] connect() returned false");
        lastBleError_.store(pClient_->getLastError(), std::memory_order_release);
        connectPending_.store(false, std::memory_order_release);
        confirmedDownGeneration_.store(generation, std::memory_order_release);
    }
    return ok;
}

bool ObdBleClient::connectWithGrant(ScanToken token,const char* address,uint8_t type,uint32_t timeout,bool cached) {
    if (!pClient_ || !address || !*address || pClient_->isConnected()) {
        obdClientGrant().abandon(token);
        return pClient_ && address && *address && pClient_->isConnected() &&
               pClient_->getPeerAddress()==NimBLEAddress(std::string(address),type);
    }
    uint32_t generation=activeLinkGeneration_.load()+1;
    if (!generation) generation=1;
    if (!obdClientGrant().claim(token,pClient_,generation,address,type)) {obdClientGrant().abandon(token);return false;}
    const bool started=connect(address,type,timeout,cached);
    obdClientGrant().issued(token,started);
    return started;
}
bool ObdBleClient::disconnect() {
    serviceDeferredLinkState();
    if (!pClient_) {
        clearLinkState(false);
        clearCharacteristicHandles();
        confirmedDownGeneration_.store(activeLinkGeneration_.load(std::memory_order_acquire),
                                       std::memory_order_release);
        return true;
    }

    const bool connected = pClient_->isConnected();
    const bool connectPending = connectPending_.load(std::memory_order_acquire);
    const bool hasConnectionHandle = pClient_->getConnHandle() != static_cast<uint16_t>(-1);
    if (!connected && !connectPending && !hasConnectionHandle) {
        clearLinkState(false);
        clearCharacteristicHandles();
        confirmedDownGeneration_.store(activeLinkGeneration_.load(std::memory_order_acquire),
                                       std::memory_order_release);
        return true;
    }

    const bool accepted = connected || hasConnectionHandle ? pClient_->disconnect() : pClient_->cancelConnect();
    if (!accepted) {
        lastBleError_.store(pClient_->getLastError(), std::memory_order_release);
        return false;
    }

    // The transport owner has fenced all new work, so handles can be retired
    // now. Callback-visible connection state remains authoritative until the
    // actual link-down callback arrives.
    clearCharacteristicHandles();
    return true;
}

bool ObdBleClient::isConnected() const {
    return pClient_ && pClient_->isConnected();
}

bool ObdBleClient::isSecurityReady() const {
    if (pClient_ && pClient_->isConnected()) {
        const_cast<ObdBleClient*>(this)->syncSecurityStateFromConnInfo();
    }
    return securityReady_.load(std::memory_order_acquire);
}

bool ObdBleClient::isEncrypted() const {
    if (pClient_ && pClient_->isConnected()) {
        const_cast<ObdBleClient*>(this)->syncSecurityStateFromConnInfo();
    }
    return encrypted_.load(std::memory_order_acquire);
}

bool ObdBleClient::isBonded() const {
    if (pClient_ && pClient_->isConnected()) {
        const_cast<ObdBleClient*>(this)->syncSecurityStateFromConnInfo();
    }
    return bonded_.load(std::memory_order_acquire);
}

bool ObdBleClient::isAuthenticated() const {
    if (pClient_ && pClient_->isConnected()) {
        const_cast<ObdBleClient*>(this)->syncSecurityStateFromConnInfo();
    }
    return authenticated_.load(std::memory_order_acquire);
}

bool ObdBleClient::deleteBond(const char* address, uint8_t addrType) {
    if (!address || address[0] == '\0' || bleBondRecoveryPending()) {
        return false;
    }

    NimBLEAddress addr{std::string(address), addrType};
    if (!NimBLEDevice::isBonded(addr) && pClient_ && pClient_->isConnected()) {
        const NimBLEConnInfo info = pClient_->getConnInfo();
        const NimBLEAddress idAddr = info.getIdAddress();
        if (!idAddr.isNull() && NimBLEDevice::isBonded(idAddr)) {
            addr = idAddr;
        }
    }

    if (!NimBLEDevice::isBonded(addr)) {
        return false;
    }

    const bool deleted = NimBLEDevice::deleteBond(addr);
    if (deleted && pClient_ && pClient_->isConnected() && pClient_->getPeerAddress() == addr) {
        clearLinkState(false);
    }
    return deleted;
}

ObdBleClient::Discovery ObdBleClient::discoverServices(obd::Adapter expected, obd::WriteModes& modes) {
    serviceDeferredLinkState();
    // discoverAttributes() invalidates the previous connection's attribute pointers.
    clearCharacteristicHandles();
    if (!pClient_ || !pClient_->isConnected() || linkDownFence_.pending()) {
        return Discovery::Failed;
    }

    syncSecurityStateFromConnInfo();
    connectPending_.store(false, std::memory_order_release);
    const bool complete = pClient_->discoverAttributes();
    if (!pClient_->isConnected() || linkDownFence_.pending()) {
        lastBleError_.store(pClient_->getLastError(), std::memory_order_release);
        return Discovery::Failed;
    }

    // Single-UUID lookups start more blocking discovery on a miss. Use the refreshed
    // cache and require exactly one supported service, even on a saved reconnect.
    const AdapterProfile* profile = nullptr;
    NimBLERemoteService* service = nullptr;
    for (auto* candidate : pClient_->getServices(false)) {
        for (const auto& known : kProfiles) {
            if (!(candidate->getUUID() == known.service)) continue;
            if (service || (expected != obd::Adapter::Unknown && expected != known.adapter)) {
                return Discovery::ProfileMismatch;
            }
            profile = &known;
            service = candidate;
        }
    }
    if (!complete && (!profile || profile->adapter != obd::Adapter::Cx)) {
        lastBleError_.store(pClient_->getLastError(), std::memory_order_release);
        return Discovery::Failed;
    }
    if (!profile) return Discovery::ProfileMismatch;

    NimBLERemoteCharacteristic* notify = nullptr;
    NimBLERemoteCharacteristic* write = nullptr;
    for (auto* characteristic : service->getCharacteristics(false)) {
        if (characteristic->getUUID() == profile->notify) {
            if (notify) return Discovery::ProfileMismatch;
            notify = characteristic;
        } else if (characteristic->getUUID() == profile->write) {
            if (write) return Discovery::ProfileMismatch;
            write = characteristic;
        }
    }
    // An unrelated descriptor can interrupt the full refresh. Preserve targeted
    // CX discovery only inside a freshly identified CX service.
    if (!complete) {
        if (!notify) notify = service->getCharacteristic(profile->notify);
        if (!write) write = service->getCharacteristic(profile->write);
        if (!notify || !write || !notify->getDescriptor(kNotifyCccd)) {
            lastBleError_.store(pClient_->getLastError(), std::memory_order_release);
            return Discovery::Failed;
        }
    }
    if (!notify || !notify->canNotify() || !hasNotifyCccd(notify) || !write ||
        !(write->canWrite() || write->canWriteNoResponse())) {
        return Discovery::ProfileMismatch;
    }
    if (!pClient_->isConnected() || linkDownFence_.pending()) return Discovery::Failed;

    modes = obd::WriteModes::Both;
    if (!write->canWrite()) modes = obd::WriteModes::WithoutResponse;
    if (!write->canWriteNoResponse()) modes = obd::WriteModes::WithResponse;
    pTxChar_ = notify;
    pRxChar_ = write;
    lastBleError_.store(0, std::memory_order_release);
    return Discovery::Ready;
}

bool ObdBleClient::writeCommand(const char* cmd, bool withResponse) {
    serviceDeferredLinkState();
    NimBLERemoteCharacteristic* const rxChar = pRxChar_;
    if (!rxChar || !pClient_ || !pClient_->isConnected() || !cmd || linkDownFence_.pending())
        return false;
    syncSecurityStateFromConnInfo();
    const bool ok = rxChar->writeValue(reinterpret_cast<const uint8_t*>(cmd), strlen(cmd), withResponse);
    const bool linkStayedUp = !linkDownFence_.pending();
    lastBleError_.store(ok && linkStayedUp ? 0 : pClient_->getLastError(), std::memory_order_release);
    return ok && linkStayedUp;
}

bool ObdBleClient::subscribeNotify(void (*callback)(const uint8_t* data, size_t len)) {
    serviceDeferredLinkState();
    NimBLERemoteCharacteristic* const txChar = pTxChar_;
    if (!txChar || linkDownFence_.pending())
        return false;
    if (!pClient_ || !pClient_->isConnected()) {
        Serial.println("[OBD] subscribeNotify: connection lost before subscribe");
        return false;
    }
    syncSecurityStateFromConnInfo();

    // Keep the acknowledged CCCD write used by both adapters.
    const bool ok = txChar->subscribe(
        true, [callback](NimBLERemoteCharacteristic* /*chr*/, uint8_t* data, size_t length, bool /*isNotify*/) {
            if (callback && data && length > 0) {
                callback(data, length);
            }
        }, true);
    const bool linkStayedUp = !linkDownFence_.pending();
    const int error = ok && linkStayedUp ? 0 : pClient_->getLastError();
    lastBleError_.store(error, std::memory_order_release);
    if (!ok || !linkStayedUp) {
        Serial.printf("[OBD] subscribeNotify: failed rc=%d\n", error);
    }
    return ok && linkStayedUp;
}

int8_t ObdBleClient::getRssi(uint32_t nowMs) {
    if (!pClient_ || !pClient_->isConnected())
        return 0;

    if (nowMs - lastRssiQueryMs_ >= RSSI_QUERY_INTERVAL_MS) {
        lastRssiQueryMs_ = nowMs;
        cachedRssi_ = static_cast<int8_t>(pClient_->getRssi());
    }
    return cachedRssi_;
}

#endif // !UNIT_TEST || V1_LINKED_TEST_OBD_BLE_CLIENT
