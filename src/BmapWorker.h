#pragma once

#include <QObject>
#include <QThread>
#include <QTimer>
#include <QString>
#include <QVector>
#include <functional>
#include <memory>
#include <mutex>

#include "bmap.h"
#include "Logging.h"
#include "NcOptions.h"

struct EqState {
    int8_t bass = 0;
    int8_t mid = 0;
    int8_t treble = 0;

    bool operator==(const EqState& o) const {
        return bass == o.bass && mid == o.mid && treble == o.treble;
    }
    bool operator!=(const EqState& o) const { return !(*this == o); }
};
Q_DECLARE_METATYPE(EqState)

struct ModeInfo {
    uint8_t idx = 0;
    QString name;
    uint8_t cncLevel = 0;
    uint8_t spatial = 0;
    bool windBlock = true;
    bool ancToggle = true;
    bool editable = false;
    bool configured = false;
    bool active = false;
};
Q_DECLARE_METATYPE(ModeInfo)
Q_DECLARE_METATYPE(QList<ModeInfo>)

struct DeviceState {
    enum Control {
        Level = 1, Anc = 2, WindAndSpatial = 4, Modes = 8, EditModes = 16, Equalizer = 32,
        Sidetone = 64, Multipoint = 128, ToggleMultipoint = 256, AutoPause = 512,
        PowerOff = 1024, NoisePresets = 2048
    };
    Q_DECLARE_FLAGS(Controls, Control)
    Controls controls;
    static Controls controlsFor(const bmap::DeviceConfig& config);

    uint8_t battery = 0;
    QString mode;
    uint8_t cncLevel = 0;
    uint8_t cncMax = 10;
    EqState eq;
    QString deviceName;
    QString firmware;
    QString sidetone;
    QString spatial;
    QString mac;
    QString deviceType;
    bool multipoint = false;
    bool autoPause = false;
    bool ancEnabled = true;
    bool windBlock = false;
    bool connected = false;

    bool operator==(const DeviceState& o) const {
        return connected == o.connected
            && controls == o.controls
            && battery == o.battery
            && cncLevel == o.cncLevel
            && cncMax == o.cncMax
            && multipoint == o.multipoint
            && autoPause == o.autoPause
            && ancEnabled == o.ancEnabled
            && windBlock == o.windBlock
            && mode == o.mode
            && deviceName == o.deviceName
            && firmware == o.firmware
            && sidetone == o.sidetone
            && spatial == o.spatial
            && mac == o.mac
            && deviceType == o.deviceType
            && eq == o.eq;
    }
    bool operator!=(const DeviceState& o) const { return !(*this == o); }
};
Q_DECLARE_METATYPE(DeviceState)

// Sentinel: catch the case where a future field is added to DeviceState and
// the operator== above isn't updated to compare it. sizeof is not a perfect
// proxy (alignment padding can absorb small adds), but it catches the
// common cases — a new QString, bool, or integer field will move the size.
// If this fires, update both the struct footprint and operator==.
static_assert(sizeof(DeviceState) <= 256,
              "DeviceState grew: update operator== alongside the new field");

// Runs all blocking bmap I/O on a dedicated thread.
// The GUI thread queues requests via slots; results come back as signals.
class BmapWorker : public QObject {
    Q_OBJECT

public:
    // Test seam: hand the worker a connection built on a mock transport so
    // slots can be exercised without Bluetooth. Public so tests can reach
    // it; production code goes through connectDevice().
    void setConnectionForTest(std::unique_ptr<bmap::BmapConnection> conn) {
        std::lock_guard lock(mutex_);
        conn_ = std::move(conn);
    }

    // Build the SETGET packet that rewrites profile slot `idx` in place. Uses
    // the device config's own builder, so 40-byte (QC Ultra 2) and 39-byte
    // (prince, QC45) layouts each get the right payload. Existing voice-prompt
    // bytes for the slot are carried over.
    std::vector<uint8_t> buildModeWrite(uint8_t idx, const QString& name, uint8_t cnc,
                                        uint8_t spatial, bool windBlock, bool ancToggle) {
        const auto& cfg = conn_->config();
        if (!cfg.mode_config) throw std::runtime_error("mode_config not supported");
        if (!cfg.build_mode_config)
            throw std::runtime_error("Profile editing not supported on this device");
        uint8_t p1 = 0, p2 = 0;
        for (auto& m : conn_->modes()) {
            if (m.mode_idx == idx) { p1 = m.prompt_b1; p2 = m.prompt_b2; break; }
        }
        auto payload = cfg.build_mode_config(
            idx, name.toStdString(), cnc, spatial, windBlock, ancToggle, p1, p2);
        return bmap::bmap_packet(cfg.mode_config->fblock, cfg.mode_config->func,
                                 bmap::Operator::SetGet, payload);
    }

    static QString friendlyConnectError(const std::string& raw) {
        const QString s = QString::fromStdString(raw);
        struct Pair { const char* needle; const char* msg; };
        static constexpr Pair kMap[] = {
            {"Host is down",              "Headphones appear to be off or out of range."},
            {"No route to host",          "Cannot reach the headphones — are they powered on?"},
            {"Headphones busy",           "Headphones are busy — try again in a few seconds."},
            {"Device or resource busy",   "Bluetooth is busy — try again in a moment."},
            {"Operation now in progress", "Connection timed out — headphones not responding."},
            {"Connection timed out",      "Connection timed out — headphones not responding."},
            {"Connection refused",        "Headphones refused the connection."},
        };
        for (const auto& p : kMap) {
            if (s.contains(QLatin1String(p.needle))) return QString::fromUtf8(p.msg);
        }
        return s;
    }

    explicit BmapWorker(QObject* parent = nullptr) : QObject(parent) {}

    // The types the worker's queued slots and signals carry. Qt before 6.5
    // cannot queue a uint8_t argument without this; TrayIcon calls it before
    // its first invokeMethod.
    static void registerMetaTypes() {
        qRegisterMetaType<uint8_t>("uint8_t");
        qRegisterMetaType<int8_t>("int8_t");
        qRegisterMetaType<NcOptions>("NcOptions");
        qRegisterMetaType<EqState>("EqState");
        qRegisterMetaType<DeviceState>("DeviceState");
        qRegisterMetaType<QStringList>("QStringList");
        qRegisterMetaType<ModeInfo>("ModeInfo");
        qRegisterMetaType<QList<ModeInfo>>("QList<ModeInfo>");
    }

    // What a connect produces: the connection and the address and device
    // type it reached.
    struct Link {
        std::unique_ptr<bmap::BmapConnection> conn;
        QString mac;
        QString deviceType;
    };
    // Opens a link to (mac, deviceType); either may be empty for auto-detect.
    // Throws on failure, with the errno text friendlyConnectError() maps.
    using Connector = std::function<Link(const QString& mac, const QString& deviceType)>;

    // Replace Bluetooth with another connector (the simulated headset).
    // Set before the worker thread starts.
    void setConnector(Connector c) { connector_ = std::move(c); }

signals:
    void statusReady(DeviceState state);
    void ncOptionsReady(NcOptions options);
    void cncApplied(int level);
    void modesReady(QStringList modes);
    void modeDetailsReady(QList<ModeInfo> modes, uint8_t activeIdx);
    void error(QString message);
    void disconnected();
    void busy(bool working);

public slots:
    void connectDevice(const QString& mac, const QString& deviceType, bool announceError) {
        // Declaration order matters: BusyGuard is constructed (busy=true) before
        // we take the lock, and its destructor runs AFTER lock_guard's, so
        // busy=false fires once the mutex is released. Any queued worker slot
        // waiting on the mutex sees a clean "released, not busy" state.
        BusyGuard guard(this);
        qCInfo(lcWorker) << "connectDevice: mac=" << (mac.isEmpty() ? "<auto>" : mac)
                         << "type=" << (deviceType.isEmpty() ? "<auto>" : deviceType)
                         << "announceError=" << announceError;

        std::lock_guard lock(mutex_);

        // Close any existing socket and give bluez time to release the rfcomm
        // channel. Without this settle delay the next bmap::connect() race-
        // loses to the kernel and returns EBUSY.
        if (conn_) {
            qCInfo(lcWorker) << "connectDevice: closing existing connection first";
            conn_.reset();
            QThread::msleep(kReconnectSettleMs);
        }

        // bmap::connect() requires a device type alongside an explicit MAC.
        // A saved MAC without a type falls back to auto-detection.
        const QString connectMac = deviceType.isEmpty() ? QString() : mac;

        // The library already retries a busy channel with backoff, so busy and
        // bad-argument errors end the loop here. Other failures (link drop
        // mid-handshake, timeouts) get one more try.
        std::string lastErr;
        for (int attempt = 1; attempt <= kConnectMaxAttempts; ++attempt) {
            try {
                Link link = connector_(connectMac, deviceType);
                conn_ = std::move(link.conn);
                connMac_ = link.mac;
                connDeviceType_ = link.deviceType;
                qCInfo(lcWorker) << "connectDevice: success on attempt" << attempt
                                 << "mac=" << connMac_ << "type=" << connDeviceType_;
                emitStatus();
                return;
            } catch (const bmap::busy_error& e) {
                lastErr = e.what();
                qCWarning(lcWorker) << "connectDevice: headphones busy:" << e.what();
                break;
            } catch (const std::invalid_argument& e) {
                lastErr = e.what();
                qCWarning(lcWorker) << "connectDevice: invalid arguments:" << e.what();
                break;
            } catch (const std::exception& e) {
                lastErr = e.what();
                qCWarning(lcWorker) << "connectDevice: attempt" << attempt
                                    << "of" << kConnectMaxAttempts << "failed:" << e.what();
                if (attempt < kConnectMaxAttempts) {
                    QThread::msleep(kConnectRetryDelayMs);
                }
            }
        }

        conn_.reset();
        if (announceError) {
            emit error(friendlyConnectError(lastErr));
        }
        lastEmittedState_ = DeviceState{};
        emit statusReady(lastEmittedState_);
    }

    void refresh() {
        std::lock_guard lock(mutex_);
        if (!conn_) {
            qCDebug(lcWorker) << "refresh: no connection, skipping";
            if (lastEmittedState_.connected) {
                lastEmittedState_ = DeviceState{};
                emit statusReady(lastEmittedState_);
            }
            return;
        }
        try {
            qCDebug(lcWorker) << "refresh: polling status";
            emitStatus();
        } catch (const std::exception& e) {
            qCWarning(lcWorker) << "refresh: failed:" << e.what();
            conn_.reset();
            emit error(QString::fromStdString(e.what()));
            lastEmittedState_ = DeviceState{};
            emit disconnected();
        }
    }

    void fetchNcOptions();
    void saveNcOptions(NcOptions changes);

    void setCnc(uint8_t level) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_cnc(level);
            emit cncApplied(level);
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void setMode(const QString& mode) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_mode(mode.toStdString());
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void setEq(int8_t bass, int8_t mid, int8_t treble) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_eq(bass, mid, treble);
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void setSidetone(const QString& level) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_sidetone(level.toStdString());
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void setSpatial(const QString& mode) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_spatial(mode.toStdString());
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void setName(const QString& name) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            qCInfo(lcWorker) << "setName:" << name;
            conn_->set_name(name.toStdString());
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void setMultipoint(bool on) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_multipoint(on);
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void setAnc(bool on) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_anc(on);
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void setWind(bool on) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_wind(on);
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void setAutoPause(bool on) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_auto_pause(on);
            emitStatus();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void fetchModes() {
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            auto modes = conn_->modes();
            QStringList names;
            for (auto& m : modes) {
                if (m.configured && m.name != "None")
                    names << QString::fromStdString(m.name);
            }
            for (auto& [name, _] : conn_->config().preset_modes) {
                auto qname = QString::fromStdString(name);
                if (!names.contains(qname))
                    names.prepend(qname);
            }
            emit modesReady(names);
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void fetchModeDetails() {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            emitModeDetails();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void saveMode(uint8_t idx, const QString& name, uint8_t cnc,
                  uint8_t spatial, bool windBlock, bool ancToggle) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            // If idx == 255, create new profile
            if (idx == 255) {
                conn_->create_profile(name.toStdString(), cnc, spatial, windBlock, ancToggle);
            } else {
                conn_->send_raw(buildModeWrite(idx, name, cnc, spatial, windBlock, ancToggle));
            }
            emitModeDetails();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void deleteMode(const QString& name) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->delete_profile(name.toStdString());
            emitModeDetails();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void activateMode(const QString& name) {
        BusyGuard guard(this);
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->set_mode(name.toStdString());
            emitStatus();
            emitModeDetails();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void powerOff() {
        std::lock_guard lock(mutex_);
        if (!conn_) return;
        try {
            conn_->power_off();
            conn_.reset();
            lastEmittedState_ = DeviceState{};
            emit disconnected();
        } catch (const std::exception& e) { emit error(QString::fromStdString(e.what())); }
    }

    void disconnect() {
        std::lock_guard lock(mutex_);
        conn_.reset();
        lastEmittedState_ = DeviceState{};
        emit disconnected();
    }

private:
    // RAII helper that emits busy(true) on construction, busy(false) on destruction
    struct BusyGuard {
        BmapWorker* w;
        BusyGuard(BmapWorker* w) : w(w) { emit w->busy(true); }
        ~BusyGuard() { emit w->busy(false); }
    };

    static constexpr int kReconnectSettleMs = 300;
    static constexpr int kConnectRetryDelayMs = 500;
    static constexpr int kConnectMaxAttempts = 2;

    // Translate kernel errno strings from libbmap's "Failed to connect ...:"
    // wrapper into messages a user can actually act on.
    //
    // Contract: libbmap (lib/bosectl/cpp/src/transport.cpp) wraps connect
    // failures as "Failed to connect to <mac>: <strerror(errno)>". If that
    // format ever changes, or if strerror() becomes localized, this matcher
    // falls through to the raw text — still correct, just less friendly.
    // The needles are substrings, not prefixes, so wrapper-text changes only
    // cost us the translation, not the error surface.

    // Bluetooth: bmap::connect(), and when no MAC was given, the address
    // and type discovery settles on.
    static Link bluetoothConnect(const QString& mac, const QString& deviceType) {
        Link link;
        link.conn = bmap::connect(mac.toStdString(), deviceType.toStdString());
        link.mac = mac;
        link.deviceType = deviceType;
        if (link.mac.isEmpty()) {
            auto detected = bmap::find_bmap_device();
            if (detected) {
                link.mac = QString::fromStdString(detected->first);
                link.deviceType = QString::fromStdString(detected->second);
            }
        }
        return link;
    }

    Connector connector_ = &BmapWorker::bluetoothConnect;
    std::unique_ptr<bmap::BmapConnection> conn_;
    std::mutex mutex_;
    QString connMac_;
    QString connDeviceType_;

    // Last DeviceState we emitted via statusReady(). Lets emitStatus() skip
    // re-emissions that would be byte-identical to the previous one, quieting
    // the poll loop's log/UI churn when nothing has actually changed.
    DeviceState lastEmittedState_;

    // Must be called with mutex_ held
    void emitModeDetails() {
        auto allModes = conn_->modes();
        auto activeIdx = conn_->mode_idx();
        QList<ModeInfo> result;

        for (auto& [name, preset] : conn_->config().preset_modes) {
            ModeInfo mi;
            mi.idx = preset.idx;
            mi.name = QString::fromStdString(name);
            mi.editable = false;
            mi.configured = true;
            mi.active = (preset.idx == activeIdx);
            for (auto& m : allModes) {
                if (m.mode_idx == preset.idx) {
                    mi.cncLevel = m.cnc_level;
                    mi.spatial = m.spatial;
                    mi.windBlock = m.wind_block;
                    mi.ancToggle = m.anc_toggle;
                    break;
                }
            }
            result.append(mi);
        }

        for (auto& m : allModes) {
            if (!m.editable) continue;
            if (!m.configured || m.name == "None") continue;
            ModeInfo mi;
            mi.idx = m.mode_idx;
            mi.name = QString::fromStdString(m.name);
            mi.cncLevel = m.cnc_level;
            mi.spatial = m.spatial;
            mi.windBlock = m.wind_block;
            mi.ancToggle = m.anc_toggle;
            mi.editable = true;
            mi.configured = true;
            mi.active = (m.mode_idx == activeIdx);
            result.append(mi);
        }

        emit modeDetailsReady(result, activeIdx);
    }

    void emitStatus() {
        DeviceState ds = buildStatus();
        if (ds == lastEmittedState_) {
            qCDebug(lcWorker) << "emitStatus: no change, skipping";
            return;
        }
        lastEmittedState_ = ds;
        emit statusReady(ds);
    }

    DeviceState buildStatus() {
        auto s = conn_->status();
        DeviceState ds;
        ds.connected = true;
        ds.controls = DeviceState::controlsFor(conn_->config());
        ds.battery = s.battery;
        ds.mode = QString::fromStdString(s.mode);
        ds.cncLevel = s.cnc_level;
        ds.cncMax = s.cnc_max;
        ds.deviceName = QString::fromStdString(s.name);
        ds.firmware = QString::fromStdString(s.firmware);
        ds.sidetone = QString::fromStdString(s.sidetone);
        ds.multipoint = s.multipoint;
        ds.autoPause = s.auto_pause;
        ds.mac = connMac_;
        ds.deviceType = connDeviceType_;

        for (auto& b : s.eq) {
            if (b.band_id == 0) ds.eq.bass = b.current;
            else if (b.band_id == 1) ds.eq.mid = b.current;
            else if (b.band_id == 2) ds.eq.treble = b.current;
        }

        // The library chooses direct audio settings, a mode or the CNC flags.
        if (!ds.controls.testFlag(DeviceState::WindAndSpatial) &&
            !ds.controls.testFlag(DeviceState::Anc)) return ds;
        try {
            auto as = conn_->audio_settings();
            ds.cncLevel = as[0];
            switch (as[2]) {
                case 0: ds.spatial = "off"; break;
                case 1: ds.spatial = "room"; break;
                case 2: ds.spatial = "head"; break;
                default: ds.spatial = "off"; break;
            }
            ds.windBlock = as[3] != 0;
            ds.ancEnabled = as[4] != 0;
        } catch (...) {
            ds.spatial = "off";
        }

        return ds;
    }
};
