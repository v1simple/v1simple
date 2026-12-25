#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <cctype>
#include <memory>
#include <string>
#include <vector>

// Pull in FreeRTOS mock so headers that include <NimBLEDevice.h> get
// TickType_t, portMUX_TYPE, pdTRUE, xSemaphoreTake etc. automatically
#include "freertos/FreeRTOS.h"

// BLE security / pairing constants
static constexpr size_t BLE_HS_ADV_MAX_FIELD_SZ = 29;
static constexpr int BLE_HS_ETIMEOUT            = 13;
static constexpr int BLE_ERR_AUTH_FAIL          = 0x05;
static constexpr int BLE_ERR_PINKEY_MISSING     = 0x06;
static constexpr int BLE_ERR_CONN_SPVN_TMO      = 0x08;
static constexpr int BLE_ERR_REM_USER_CONN_TERM = 0x13;
static constexpr int BLE_ERR_CONN_TERM_LOCAL    = 0x16;
constexpr int BLE_HS_HCI_ERR(int status) { return status ? 0x200 + status : 0; }
static constexpr int BLE_HS_ENOTSYNCED           = 22;
static constexpr int BLE_HS_ENOTCONN             = 7;
static constexpr uint16_t BLE_HS_CONN_HANDLE_NONE = 0xFFFF;
static constexpr int BLE_SM_IO_CAP_NO_IO        = 3;
static constexpr int BLE_SM_PAIR_KEY_DIST_ENC   = 0x01;
static constexpr int BLE_SM_PAIR_KEY_DIST_ID    = 0x02;

static constexpr uint8_t BLE_ADDR_PUBLIC = 0;
static constexpr int BLE_UUID_TYPE_16 = 16;
static constexpr int BLE_UUID_TYPE_128 = 128;
static constexpr int ESP_PWR_LVL_P9 = 11;

// BLE PHY constants
static constexpr uint8_t BLE_GAP_LE_PHY_1M       = 1;
static constexpr uint8_t BLE_GAP_LE_PHY_2M       = 2;
static constexpr uint8_t BLE_GAP_LE_PHY_CODED    = 3;
static constexpr uint8_t BLE_GAP_LE_PHY_1M_MASK  = 0x01;
static constexpr uint8_t BLE_GAP_LE_PHY_2M_MASK  = 0x02;

enum class NimBLETxPowerType { All = 0, Advertise = 1, Scan = 2, Connection = 3 };

enum NIMBLE_PROPERTY : uint32_t {
    READ = 1 << 0,
    NOTIFY = 1 << 1,
    WRITE_NR = 1 << 2,
    WRITE = 1 << 3,
};

struct MockNotifyAttempt {
    std::string uuid;
    std::vector<uint8_t> data;
    uint16_t connHandle;
    bool accepted;
};

class NimBLEScanCallbacks;

struct MockScanSettings {
    NimBLEScanCallbacks* callbacks = nullptr;
    uint16_t intervalMs = 0;
    uint16_t windowMs = 0;
    uint8_t maxResults = 0xFF;
    bool active = false;
    uint8_t filterDuplicates = 1;
};

struct MockNimBLEState {
    uint32_t createServerCalls = 0;
    uint32_t createServiceCalls = 0;
    uint32_t registerServerCalls = 0;
    bool registerServerResult = true;
    uint32_t createCharacteristicCalls = 0;
    uint32_t updateConnParamsCalls = 0;
    uint32_t serverDisconnectCalls = 0;
    uint32_t characteristicNotifyCalls = 0;
    uint32_t startAdvertisingCalls = 0;
    uint32_t stopAdvertisingCalls = 0;
    uint32_t setMinIntervalCalls = 0;
    uint32_t setMaxIntervalCalls = 0;
    uint16_t minInterval = 0;
    uint16_t maxInterval = 0;
    uint32_t scanStartCalls = 0;
    uint32_t setScanCallbacksCalls = 0;
    bool scanStartResult = true;
    bool scanning = false;
    MockScanSettings scanSettings;
    MockScanSettings scanAtStart;
    std::string lastNotifyUuid;
    std::vector<uint8_t> lastNotifyData;
    uint16_t lastNotifyConnHandle = BLE_HS_CONN_HANDLE_NONE;
    std::vector<MockNotifyAttempt> notifyAttempts;
    std::string deviceName;
    std::string advertisementName;
    std::string scanResponseName;
    bool scanResponseNameComplete = false;
    uint16_t advertisementAppearance = 0;
    uint16_t scanResponseAppearance = 0;
    bool advertising = false;
    bool refuseAdvertisingStop = false;
    bool refuseScanResponseData = false;
    uint8_t bondCount = 0;
    bool bonded = false;
    uint32_t deleteBondCalls = 0;
    std::string lastDeletedBondAddress;
};

inline MockNimBLEState g_mock_nimble_state{};

inline void mock_reset_nimble_state() {
    g_mock_nimble_state = MockNimBLEState{};
}

class NimBLEAddress {
public:
    NimBLEAddress() = default;
    explicit NimBLEAddress(const std::string& value, uint8_t type = BLE_ADDR_PUBLIC)
        : value_(value), type_(type) {}
    bool isNull() const { return value_.empty(); }
    std::string toString() const { return value_; }
    uint8_t getType() const { return type_; }
    bool operator==(const NimBLEAddress& other) const {
        return value_ == other.value_ && type_ == other.type_;
    }
    bool operator!=(const NimBLEAddress& other) const { return !(*this == other); }

private:
    std::string value_;
    uint8_t type_ = BLE_ADDR_PUBLIC;
};

class NimBLEUUID {
public:
    NimBLEUUID() = default;
    explicit NimBLEUUID(const char* uuid)
        : value_(uuid ? uuid : "") {
        parseValue();
    }
    explicit NimBLEUUID(uint16_t uuid)
        : value_(std::to_string(uuid)), bitSize_(BLE_UUID_TYPE_16) {
        raw_[0] = static_cast<uint8_t>(uuid & 0xFFu);
        raw_[1] = static_cast<uint8_t>((uuid >> 8) & 0xFFu);
    }

    bool operator==(const NimBLEUUID& other) const {
        return bitSize_ == other.bitSize_ && memcmp(raw_, other.raw_, sizeof(raw_)) == 0;
    }
    int bitSize() const { return bitSize_; }
    const uint8_t* getValue() const { return raw_; }
    void to16() {
        if (bitSize_ != BLE_UUID_TYPE_128 || !isV1Base()) {
            return;
        }
        const uint8_t lo = raw_[12];
        const uint8_t hi = raw_[13];
        memset(raw_, 0, sizeof(raw_));
        raw_[0] = lo;
        raw_[1] = hi;
        bitSize_ = BLE_UUID_TYPE_16;
    }
    const std::string& toString() const { return value_; }

private:
    static int hexNibble(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        return -1;
    }

    static bool parseHexByte(const std::string& text, size_t pos, uint8_t& out) {
        if (pos + 1 >= text.size()) return false;
        const int hi = hexNibble(text[pos]);
        const int lo = hexNibble(text[pos + 1]);
        if (hi < 0 || lo < 0) return false;
        out = static_cast<uint8_t>((hi << 4) | lo);
        return true;
    }

    static bool parseHex16At(const std::string& text, size_t pos, uint16_t& out) {
        uint8_t hi = 0;
        uint8_t lo = 0;
        if (!parseHexByte(text, pos, hi) || !parseHexByte(text, pos + 2, lo)) {
            return false;
        }
        out = static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
        return true;
    }

    bool isV1Base() const {
        static constexpr uint8_t kV1UuidBaseLePrefix[12] = {
            0x5E, 0xC0, 0xAE, 0x91, 0x3C, 0xF2, 0x59, 0xAA, 0xE2, 0x11, 0x05, 0x9E
        };
        return memcmp(raw_, kV1UuidBaseLePrefix, sizeof(kV1UuidBaseLePrefix)) == 0;
    }

    void parseValue() {
        memset(raw_, 0, sizeof(raw_));
        bitSize_ = BLE_UUID_TYPE_128;

        if (value_.size() == 4) {
            uint16_t shortUuid = 0;
            if (parseHex16At(value_, 0, shortUuid)) {
                bitSize_ = BLE_UUID_TYPE_16;
                raw_[0] = static_cast<uint8_t>(shortUuid & 0xFFu);
                raw_[1] = static_cast<uint8_t>((shortUuid >> 8) & 0xFFu);
            }
            return;
        }

        static constexpr const char* kV1Suffix = "-9E05-11E2-AA59-F23C91AEC05E";
        if (value_.size() == 36 &&
            value_.compare(8, strlen(kV1Suffix), kV1Suffix) == 0) {
            uint16_t shortUuid = 0;
            if (parseHex16At(value_, 4, shortUuid)) {
                static constexpr uint8_t kV1UuidBaseLePrefix[12] = {
                    0x5E, 0xC0, 0xAE, 0x91, 0x3C, 0xF2, 0x59, 0xAA,
                    0xE2, 0x11, 0x05, 0x9E
                };
                memcpy(raw_, kV1UuidBaseLePrefix, sizeof(kV1UuidBaseLePrefix));
                raw_[12] = static_cast<uint8_t>(shortUuid & 0xFFu);
                raw_[13] = static_cast<uint8_t>((shortUuid >> 8) & 0xFFu);
                raw_[14] = 0xA0;
                raw_[15] = 0x92;
            }
        }
    }

    std::string value_;
    int bitSize_ = BLE_UUID_TYPE_128;
    uint8_t raw_[16] = {0};
};

class NimBLEConnInfo {
public:
    uint16_t getConnHandle() const { return connHandle_; }
    void setConnHandle(uint16_t handle) { connHandle_ = handle; }
    uint16_t getConnInterval() const { return 12; }
    uint16_t getConnLatency() const { return 0; }
    bool isEncrypted() const { return encrypted_; }
    bool isBonded() const { return bonded_; }
    bool isAuthenticated() const { return authenticated_; }
    NimBLEAddress getIdAddress() const { return idAddress_; }

    void setSecurityState(bool encrypted, bool bonded, bool authenticated) {
        encrypted_ = encrypted;
        bonded_ = bonded;
        authenticated_ = authenticated;
    }
    void setIdAddress(const NimBLEAddress& address) { idAddress_ = address; }

private:
    uint16_t connHandle_ = 1;
    bool encrypted_ = false;
    bool bonded_ = false;
    bool authenticated_ = false;
    NimBLEAddress idAddress_;
};

class NimBLEAdvertisedDevice {
public:
    NimBLEAdvertisedDevice() = default;
    NimBLEAdvertisedDevice(const std::string& name, const NimBLEAddress& address, int rssi)
        : name_(name), address_(address), rssi_(rssi) {}
    bool haveName() const { return !getName().empty(); }
    std::string getName() const { return name_; }
    const NimBLEAddress& getAddress() const { return address_; }
    int getRSSI() const { return rssi_; }
    bool isAdvertisingService(const NimBLEUUID&) const { return false; }
    int getAddressType() const { return address_.getType(); }

private:
    std::string name_;
    NimBLEAddress address_;
    int rssi_ = -70;
};
class NimBLEScanResults {};

// Forward declaration needed by NimBLERemoteService
class NimBLERemoteCharacteristic;

class NimBLERemoteService {
public:
    explicit NimBLERemoteService(const char* uuid = "") : uuid_(uuid) {}
    NimBLEUUID getUUID() const { return uuid_; }
    const std::vector<NimBLERemoteCharacteristic*>& getCharacteristics(bool refresh = false) {
        if (refresh) ++lookupCalls_;
        return characteristics_;
    }
    uint32_t lookupCalls() const { return lookupCalls_; }
    NimBLERemoteCharacteristic* getCharacteristic(const NimBLEUUID& uuid);
    NimBLERemoteCharacteristic* getCharacteristic(const char* uuid);
    void addCharacteristic(NimBLERemoteCharacteristic* characteristic) {
        if (characteristic) {
            characteristics_.push_back(characteristic);
        }
    }

private:
    NimBLEUUID uuid_;
    uint32_t lookupCalls_ = 0;
    std::vector<NimBLERemoteCharacteristic*> characteristics_;
};

class NimBLERemoteDescriptor {
public:
    explicit NimBLERemoteDescriptor(const char* uuid = "") : uuid_(uuid) {}
    NimBLEUUID getUUID() const { return uuid_; }
    bool writeValue(const uint8_t*, size_t, bool = false) { return true; }

private:
    NimBLEUUID uuid_;
};

class NimBLERemoteCharacteristic {
public:
    explicit NimBLERemoteCharacteristic(const char* uuid = "")
        : uuid_(uuid ? uuid : "") {}

    bool writeValue(const uint8_t* data, size_t length, bool response) {
        lastWriteResponse_ = response;
        writeValueCalls_++;
        lastWriteValue_.assign(data, data + length);
        if (writeEntryHook_) {
            writeEntryHook_();
        }
        return writeValueResult_;
    }
    bool canWrite() const { return canWrite_; }
    bool canWriteNoResponse() const { return canWriteNoResponse_; }
    void setCanWrite(bool value) { canWrite_ = value; }
    void setCanWriteNoResponse(bool value) { canWriteNoResponse_ = value; }
    bool lastWriteResponse() const { return lastWriteResponse_; }
    bool canNotify() const { return canNotify_; }
    bool canIndicate() const { return canIndicate_; }
    bool unsubscribe() { return true; }
    bool subscribe(bool notify,
                   std::function<void(NimBLERemoteCharacteristic*, uint8_t*, size_t, bool)> callback,
                   bool response = true) {
        subscribeResponse_ = response;
        subscribeCalls_++;
        if (subscribeEntryHook_) {
            subscribeEntryHook_();
        }
        notify_ = notify;
        callback_ = subscribeResult_ ? callback : nullptr;
        return subscribeResult_;
    }
    NimBLEUUID getUUID() const { return NimBLEUUID(uuid_.c_str()); }
    void addDescriptor(NimBLERemoteDescriptor* descriptor) { descriptors_.push_back(descriptor); }
    const std::vector<NimBLERemoteDescriptor*>& getDescriptors(bool = false) const { return descriptors_; }
    NimBLERemoteDescriptor* getDescriptor(const NimBLEUUID& uuid) {
        for (auto* descriptor : descriptors_) {
            if (descriptor->getUUID() == uuid) return descriptor;
        }
        return nullptr;
    }
    void setSubscribeResult(bool ok) { subscribeResult_ = ok; }
    void setCanNotify(bool value) { canNotify_ = value; }
    void setCanIndicate(bool value) { canIndicate_ = value; }
    bool subscribeResponse() const { return subscribeResponse_; }
    bool subscribeNotifications() const { return notify_; }
    void setWriteValueResult(bool ok) { writeValueResult_ = ok; }
    void setWriteEntryHook(std::function<void()> hook) { writeEntryHook_ = std::move(hook); }
    void setSubscribeEntryHook(std::function<void()> hook) { subscribeEntryHook_ = std::move(hook); }
    uint32_t writeValueCalls() const { return writeValueCalls_; }
    const std::vector<uint8_t>& lastWriteValue() const { return lastWriteValue_; }
    uint32_t subscribeCalls() const { return subscribeCalls_; }
    void emit(uint8_t* data, size_t length) {
        if (callback_) {
            callback_(this, data, length, notify_);
        }
    }

private:
    std::string uuid_;
    std::function<void(NimBLERemoteCharacteristic*, uint8_t*, size_t, bool)> callback_;
    std::function<void()> writeEntryHook_;
    std::function<void()> subscribeEntryHook_;
    std::vector<NimBLERemoteDescriptor*> descriptors_;
    bool notify_ = true;
    bool subscribeResult_ = true;
    bool canNotify_ = true;
    bool canIndicate_ = false;
    bool subscribeResponse_ = false;
    bool canWrite_ = false;
    bool canWriteNoResponse_ = true;
    bool lastWriteResponse_ = false;
    bool writeValueResult_ = true;
    uint32_t writeValueCalls_ = 0;
    std::vector<uint8_t> lastWriteValue_;
    uint32_t subscribeCalls_ = 0;
};

inline NimBLERemoteCharacteristic* NimBLERemoteService::getCharacteristic(const NimBLEUUID& uuid) {
    ++lookupCalls_;
    for (NimBLERemoteCharacteristic* characteristic : characteristics_) {
        if (characteristic && characteristic->getUUID().toString() == uuid.toString()) {
            return characteristic;
        }
    }
    return nullptr;
}

inline NimBLERemoteCharacteristic* NimBLERemoteService::getCharacteristic(const char* uuid) {
    return getCharacteristic(NimBLEUUID(uuid));
}

class NimBLEAttValue {
public:
    NimBLEAttValue() = default;

    const uint8_t* data() const { return data_.empty() ? nullptr : data_.data(); }
    size_t size() const { return data_.size(); }
    void assign(const uint8_t* data, size_t size) { data_.assign(data, data + size); }

private:
    std::vector<uint8_t> data_;
};

class NimBLECharacteristicCallbacks;

class NimBLECharacteristic {
public:
    explicit NimBLECharacteristic(const char* uuid = "")
        : uuid_(uuid ? uuid : "") {}

    void setCallbacks(NimBLECharacteristicCallbacks* callbacks) { callbacks_ = callbacks; }
    bool notify(const uint8_t* data, size_t size, uint16_t connHandle = BLE_HS_CONN_HANDLE_NONE) {
        g_mock_nimble_state.characteristicNotifyCalls++;
        g_mock_nimble_state.lastNotifyUuid = uuid_;
        g_mock_nimble_state.lastNotifyConnHandle = connHandle;
        if (data && size > 0) {
            g_mock_nimble_state.lastNotifyData.assign(data, data + size);
        } else {
            g_mock_nimble_state.lastNotifyData.clear();
        }
        g_mock_nimble_state.notifyAttempts.push_back(
            {uuid_, g_mock_nimble_state.lastNotifyData, connHandle, notifyResult_});
        const bool accepted = notifyResult_;
        if (notifyHook_) notifyHook_();
        return accepted;
    }
    bool writeValue(const uint8_t*, size_t, bool) { return writeValueResult_; }
    NimBLEAttValue getValue() const {
        if (getValueEntryHook_) {
            getValueEntryHook_();
        }
        return value_;
    }
    void setGetValueEntryHook(std::function<void()> hook) { getValueEntryHook_ = std::move(hook); }
    NimBLEUUID getUUID() const { return NimBLEUUID(uuid_.c_str()); }
    void setValue(const uint8_t* data, size_t size) { value_.assign(data, size); }
    void setNotifyResult(bool ok) { notifyResult_ = ok; }
    void setNotifyHook(std::function<void()> hook) { notifyHook_ = std::move(hook); }
    void setWriteValueResult(bool ok) { writeValueResult_ = ok; }

private:
    std::string uuid_;
    NimBLECharacteristicCallbacks* callbacks_ = nullptr;
    std::function<void()> notifyHook_;
    std::function<void()> getValueEntryHook_;
    NimBLEAttValue value_;
    bool notifyResult_ = true;
    bool writeValueResult_ = true;
};

class NimBLEService {
public:
    explicit NimBLEService(const char* uuid = "")
        : uuid_(uuid ? uuid : "") {}

    NimBLECharacteristic* createCharacteristic(const char* uuid, uint32_t) {
        g_mock_nimble_state.createCharacteristicCalls++;
        characteristics_.push_back(std::make_unique<NimBLECharacteristic>(uuid));
        return characteristics_.back().get();
    }

    void start() {}
    NimBLEUUID getUUID() const { return NimBLEUUID(uuid_.c_str()); }

private:
    std::string uuid_;
    std::vector<std::unique_ptr<NimBLECharacteristic>> characteristics_;
};

class NimBLEServerCallbacks;

#define CONFIG_BT_NIMBLE_MAX_CONNECTIONS 3

class NimBLEServer {
public:
    bool start() {
        ++g_mock_nimble_state.registerServerCalls;
        return g_mock_nimble_state.registerServerResult;
    }
    NimBLEService* createService(const char* uuid) {
        g_mock_nimble_state.createServiceCalls++;
        services_.push_back(std::make_unique<NimBLEService>(uuid));
        return services_.back().get();
    }

    void setCallbacks(NimBLEServerCallbacks* callbacks) { callbacks_ = callbacks; }
    void updateConnParams(uint16_t, uint16_t, uint16_t, uint16_t, uint16_t) {
        g_mock_nimble_state.updateConnParamsCalls++;
    }
    int getConnectedCount() const { return static_cast<int>(peerDevices_.size()); }
    NimBLEConnInfo getPeerInfo(int) const { return NimBLEConnInfo(); }
    std::vector<uint16_t> getPeerDevices() const { return peerDevices_; }
    void setPeerDevices(std::vector<uint16_t> peers) { peerDevices_ = peers; }
    void setConnectedCount(int count) {
        peerDevices_.clear();
        for (int i = 0; i < count; ++i) peerDevices_.push_back(static_cast<uint16_t>(i));
    }
    std::function<bool(uint16_t)> disconnectHandler;
    bool disconnect(uint16_t handle, uint8_t = 0) {
        g_mock_nimble_state.serverDisconnectCalls++;
        if (disconnectHandler) return disconnectHandler(handle);
        for (auto it = peerDevices_.begin(); it != peerDevices_.end(); ++it) {
            if (*it == handle) { peerDevices_.erase(it); break; }
        }
        return true;
    }
    bool disconnect(const NimBLEConnInfo& info, uint8_t reason = 0) {
        return disconnect(info.getConnHandle(), reason);
    }

private:
    NimBLEServerCallbacks* callbacks_ = nullptr;
    std::vector<std::unique_ptr<NimBLEService>> services_;
    std::vector<uint16_t> peerDevices_;
};

class NimBLEClientCallbacks;

class NimBLEClient {
public:
    void setClientCallbacks(NimBLEClientCallbacks* callbacks) { callbacks_ = callbacks; }
    void setConnectionParams(uint16_t, uint16_t, uint16_t, uint16_t) {}
    void setConnectTimeout(unsigned long) {}
    void setConnectRetries(uint8_t) {}
    bool isConnected() const { return connected_; }
    bool disconnect() {
        disconnectCalls_++;
        if (disconnectEntryHook_) {
            disconnectEntryHook_();
        }
        if (!disconnectResult_) {
            return false;
        }
        connected_ = false;
        return true;
    }
    bool cancelConnect() const { return cancelConnectResult_; }
    int getRssi() const { return -60; }
    uint16_t getConnHandle() const { return connHandle_; }
    uint16_t getMTU() const { return mtu_; }
    void setMTU(uint16_t mtu) { mtu_ = mtu; }
    NimBLEConnInfo getConnInfo() const { return NimBLEConnInfo(); }
    NimBLEAddress getPeerAddress() const { return peerAddress_; }
    void setPeerAddress(const NimBLEAddress& address) { peerAddress_ = address; }
    bool connect(const NimBLEAddress&, bool = false, bool = false, bool = true) {
        connected_ = true;
        return true;
    }
    bool secureConnection(bool = true) { return secureConnectionResult_; }
    int getLastError() const { return lastError_; }
    bool discoverAttributes() { return discoverResult_; }
    void setDiscoverResult(bool result) { discoverResult_ = result; }
    void addService(NimBLERemoteService* service) { services_.push_back(service); }
    NimBLERemoteService* getService(const NimBLEUUID&) { ++lookupCalls_; return service_; }
    NimBLERemoteService* getService(const char*) { ++lookupCalls_; return service_; }
    const std::vector<NimBLERemoteService*>& getServices(bool refresh = false) {
        if (refresh) ++lookupCalls_;
        return services_;
    }
    uint32_t lookupCalls() const { return lookupCalls_; }
    void setService(NimBLERemoteService* service) {
        service_ = service;
        services_.clear();
        if (service) services_.push_back(service);
    }
    void setConnected(bool connected) {
        connected_ = connected;
        connHandle_ = connected ? 1 : BLE_HS_CONN_HANDLE_NONE;
    }
    void setLastError(int error) { lastError_ = error; }
    void setDisconnectResult(bool result) { disconnectResult_ = result; }
    void setCancelConnectResult(bool result) { cancelConnectResult_ = result; }
    void setDisconnectEntryHook(std::function<void()> hook) { disconnectEntryHook_ = std::move(hook); }
    uint32_t disconnectCalls() const { return disconnectCalls_; }
    void emitDisconnect(int reason);
    void reset() {
        callbacks_ = nullptr;
        service_ = nullptr;
        services_.clear();
        lookupCalls_ = 0;
        connected_ = false;
        lastError_ = 0;
        secureConnectionResult_ = true;
        discoverResult_ = true;
        disconnectResult_ = true;
        cancelConnectResult_ = true;
        connHandle_ = BLE_HS_CONN_HANDLE_NONE;
        peerAddress_ = NimBLEAddress();
        disconnectEntryHook_ = nullptr;
        disconnectCalls_ = 0;
    }

private:
    NimBLEClientCallbacks* callbacks_ = nullptr;
    NimBLERemoteService* service_ = nullptr;
    bool discoverResult_ = true;
    std::vector<NimBLERemoteService*> services_;
    uint32_t lookupCalls_ = 0;
    bool connected_ = false;
    bool secureConnectionResult_ = true;
    bool disconnectResult_ = true;
    bool cancelConnectResult_ = true;
    int lastError_ = 0;
    uint16_t mtu_ = 23;
    uint16_t connHandle_ = BLE_HS_CONN_HANDLE_NONE;
    NimBLEAddress peerAddress_;
    std::function<void()> disconnectEntryHook_;
    uint32_t disconnectCalls_ = 0;
};

class NimBLEAdvertisementData {
public:
    bool setFlags(uint8_t) { return appendField(1); }
    bool setCompleteServices(const NimBLEUUID& uuid) { return appendField(uuid.bitSize() / 8); }
    bool setAppearance(uint16_t appearance) {
        if (!appendField(2)) return false;
        appearance_ = appearance;
        return true;
    }
    bool setName(const std::string& name, bool complete = true) {
        const size_t length = std::min(name.size(), payloadLimit - 2);
        if (!appendField(length)) return false;
        name_.assign(name, 0, length);
        complete_ = complete && length == name.size();
        return true;
    }
    const std::string& name() const { return name_; }
    bool nameComplete() const { return complete_; }
    uint16_t appearance() const { return appearance_; }

private:
    static constexpr size_t payloadLimit = 31;
    size_t payloadSize_ = 0;

    bool appendField(size_t dataBytes) {
        const size_t fieldBytes = dataBytes + 2;  // Length and type precede the field data.
        if (payloadSize_ + fieldBytes > payloadLimit) return false;
        payloadSize_ += fieldBytes;
        return true;
    }

    std::string name_;
    bool complete_ = false;
    uint16_t appearance_ = 0;
};

class NimBLEAdvertising {
public:
    bool setAdvertisementData(const NimBLEAdvertisementData& data) {
        g_mock_nimble_state.advertisementName = data.name();
        g_mock_nimble_state.advertisementAppearance = data.appearance();
        return true;
    }
    bool setScanResponseData(const NimBLEAdvertisementData& data) {
        if (g_mock_nimble_state.refuseScanResponseData) return false;
        g_mock_nimble_state.scanResponseName = data.name();
        g_mock_nimble_state.scanResponseNameComplete = data.nameComplete();
        g_mock_nimble_state.scanResponseAppearance = data.appearance();
        return true;
    }
    void setMinInterval(uint16_t interval) {
        g_mock_nimble_state.minInterval = interval;
        g_mock_nimble_state.setMinIntervalCalls++;
    }
    void setMaxInterval(uint16_t interval) {
        g_mock_nimble_state.maxInterval = interval;
        g_mock_nimble_state.setMaxIntervalCalls++;
    }
    bool start() {
        g_mock_nimble_state.advertising = true;
        g_mock_nimble_state.startAdvertisingCalls++;
        return true;
    }
    bool isAdvertising() const { return g_mock_nimble_state.advertising; }
};

class NimBLEScan {
public:
    void setActiveScan(bool active) { g_mock_nimble_state.scanSettings.active = active; }
    void setScanCallbacks(NimBLEScanCallbacks* callbacks, bool wantDuplicates = false) {
        // NimBLE-Arduino updates the controller duplicate filter when it installs callbacks.
        setDuplicateFilter(!wantDuplicates);
        g_mock_nimble_state.scanSettings.callbacks = callbacks;
        g_mock_nimble_state.setScanCallbacksCalls++;
    }
    void setInterval(uint16_t ms) { g_mock_nimble_state.scanSettings.intervalMs = ms; }
    void setWindow(uint16_t ms) { g_mock_nimble_state.scanSettings.windowMs = ms; }
    void setMaxResults(uint8_t limit) { g_mock_nimble_state.scanSettings.maxResults = limit; }
    void setDuplicateFilter(uint8_t enabled) { g_mock_nimble_state.scanSettings.filterDuplicates = enabled; }
    void clearResults() {}
    bool start(uint32_t, bool, bool) {
        g_mock_nimble_state.scanAtStart = g_mock_nimble_state.scanSettings;
        g_mock_nimble_state.scanStartCalls++;
        g_mock_nimble_state.scanning = g_mock_nimble_state.scanStartResult;
        return g_mock_nimble_state.scanStartResult;
    }
    bool stop() { g_mock_nimble_state.scanning = false; return true; }
    bool isScanning() const { return g_mock_nimble_state.scanning; }
};

class NimBLEDevice {
public:
    static void init(const char*) {}
    static void deinit(bool = false) {}
    static bool setDeviceName(const char* name) {
        g_mock_nimble_state.deviceName = name ? name : "";
        return true;
    }
    static void setPower(int) {}
    static bool setDefaultPhy(uint8_t, uint8_t) { return true; }
    static int getPower(NimBLETxPowerType = NimBLETxPowerType::All) { return 9; }
    static void setMTU(uint16_t) {}
    static NimBLEScan* getScan() { static NimBLEScan scan; return &scan; }
    static NimBLEServer* createServer() {
        g_mock_nimble_state.createServerCalls++;
        static NimBLEServer server;
        return &server;
    }
    static NimBLEClient* createClient() {
        static NimBLEClient client;
        return &client;
    }
    static NimBLEAdvertising* getAdvertising() {
        static NimBLEAdvertising advertising;
        return &advertising;
    }
    static bool startAdvertising() {
        g_mock_nimble_state.advertising = true;
        g_mock_nimble_state.startAdvertisingCalls++;
        return true;
    }
    static bool startAdvertising(int) {
        g_mock_nimble_state.advertising = true;
        g_mock_nimble_state.startAdvertisingCalls++;
        return true;
    }
    static bool stopAdvertising() {
        g_mock_nimble_state.stopAdvertisingCalls++;
        if (g_mock_nimble_state.refuseAdvertisingStop) return false;
        g_mock_nimble_state.advertising = false;
        return true;
    }
    static uint8_t getNumBonds() { return g_mock_nimble_state.bondCount; }
    static bool deleteAllBonds() { return true; }
    static bool isBonded(const NimBLEAddress&) { return g_mock_nimble_state.bonded; }
    static bool deleteBond(const NimBLEAddress& address) {
        ++g_mock_nimble_state.deleteBondCalls;
        g_mock_nimble_state.lastDeletedBondAddress = address.toString();
        g_mock_nimble_state.bonded = false;
        if (g_mock_nimble_state.bondCount > 0) --g_mock_nimble_state.bondCount;
        return true;
    }
    static NimBLEAddress getAddress() { return NimBLEAddress(); }
    static void setSecurityAuth(bool, bool, bool) {}
    static void setSecurityIOCap(int) {}
    static void setSecurityInitKey(int) {}
    static void setSecurityRespKey(int) {}
};

class NimBLEClientCallbacks {
public:
    virtual ~NimBLEClientCallbacks() = default;
    virtual void onConnect(NimBLEClient*) {}
    virtual void onConnectFail(NimBLEClient*, int) {}
    virtual void onDisconnect(NimBLEClient*, int) {}
    virtual void onAuthenticationComplete(NimBLEConnInfo&) {}
    virtual void onIdentity(NimBLEConnInfo&) {}
    virtual void onPhyUpdate(NimBLEClient*, uint8_t, uint8_t) {}
};

inline void NimBLEClient::emitDisconnect(int reason) {
    connected_ = false;
    lastError_ = reason;
    if (callbacks_) {
        callbacks_->onDisconnect(this, reason);
    }
    connHandle_ = BLE_HS_CONN_HANDLE_NONE;
}

class NimBLEScanCallbacks {
public:
    virtual ~NimBLEScanCallbacks() = default;
    virtual void onResult(const NimBLEAdvertisedDevice*) {}
    virtual void onScanEnd(const NimBLEScanResults&, int) {}
};

class NimBLEServerCallbacks {
public:
    virtual ~NimBLEServerCallbacks() = default;
    virtual void onConnect(NimBLEServer*, NimBLEConnInfo&) {}
    virtual void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int) {}
};

class NimBLECharacteristicCallbacks {
public:
    virtual ~NimBLECharacteristicCallbacks() = default;
    virtual void onWrite(NimBLECharacteristic*, NimBLEConnInfo&) {}
};

inline int ble_gap_conn_rssi(uint16_t, int8_t* rssi) {
    if (rssi) {
        *rssi = -55;
    }
    return 0;
}
