#include "TrayIcon.h"

#include <QApplication>
#include <QFont>
#include <QIcon>
#include <QInputDialog>
#include <QMessageBox>
#include <QSignalBlocker>

#include "Autostart.h"
#include "HelpContent.h"
#include "Logging.h"
#include "SimDevice.h"

namespace {
// Hovering a menu entry shows the first sentence of its help.md entry, so
// the tooltips and the Help window say the same thing.
void setHelpTip(QAction* action, const QString& id) {
    action->setToolTip(HelpContent::shared().tooltip(id));
}
}  // namespace

TrayIcon::TrayIcon(std::shared_ptr<SimDevice> sim, QObject* parent)
    : QSystemTrayIcon(parent)
    , menu_(new QMenu)
    , ncWindow_(new NcWindow)
    , modeWindow_(new ModeWindow)
    , eqWindow_(new EqWindow)
    , dialogAnchor_(new QWidget)
    , worker_(new BmapWorker)
    , pollTimer_(new QTimer(this))
{
    BmapWorker::registerMetaTypes();
    setIcon(QIcon(":/bosectl-qt-unavailable.svg"));
    setToolTip("bosectl - Disconnected");

    buildMenu();
    setContextMenu(menu_);

    if (sim) {
        // The simulated headset stands in for Bluetooth. It must not reach
        // BlueZ either: the system bus is the real one even in a nest.
        worker_->setConnector([sim](const QString&, const QString&) {
            BmapWorker::Link link;
            link.conn = std::make_unique<bmap::BmapConnection>(sim->connect(), sim->config());
            link.mac = SimDevice::kMac;
            link.deviceType = sim->deviceType();
            return link;
        });
    } else {
        batteryProvider_ = new BluezBatteryProvider(this);
    }

    // Move worker to its own thread
    worker_->moveToThread(&workerThread_);
    connect(&workerThread_, &QThread::finished, worker_, &QObject::deleteLater);

    // Worker signals
    // Left click → OS notification with the current status summary. Going
    // through showMessage() routes via the org.freedesktop.Notifications
    // service, which works on Wayland where we can't create a local popup
    // without a parented window.
    connect(this, &QSystemTrayIcon::activated, this,
            [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger) showStatusNotification();
    });

    connect(worker_, &BmapWorker::busy, this, [this](bool working) {
        workerBusy_ = working;
        updateTooltip();
        ncWindow_->setBusy(working);
        eqWindow_->setBusy(working);
        modeWindow_->setBusy(working);
    });
    connect(worker_, &BmapWorker::statusReady, this, &TrayIcon::onStatusReady);
    connect(worker_, &BmapWorker::modesReady, this, &TrayIcon::onModesReady);
    connect(worker_, &BmapWorker::modeDetailsReady, this, &TrayIcon::onModeDetailsReady);
    connect(worker_, &BmapWorker::error, this, &TrayIcon::onError);
    connect(worker_, &BmapWorker::disconnected, this, &TrayIcon::onDisconnected);

    // EQ window signals
    connect(eqWindow_, &EqWindow::eqTry, this, [this](int8_t b, int8_t m, int8_t t) {
        QMetaObject::invokeMethod(worker_, "setEq", Qt::QueuedConnection,
                                  Q_ARG(int8_t, b), Q_ARG(int8_t, m), Q_ARG(int8_t, t));
    });
    connect(eqWindow_, &EqWindow::eqSave, this, [this](int8_t b, int8_t m, int8_t t) {
        settings_.setEqBass(b);
        settings_.setEqMid(m);
        settings_.setEqTreble(t);
        QMetaObject::invokeMethod(worker_, "setEq", Qt::QueuedConnection,
                                  Q_ARG(int8_t, b), Q_ARG(int8_t, m), Q_ARG(int8_t, t));
    });

    connect(worker_, &BmapWorker::cncApplied, ncWindow_, &NcWindow::levelApplied);
    connect(worker_, &BmapWorker::ncOptionsReady, ncWindow_, &NcWindow::setOptions);
    connect(ncWindow_, &NcWindow::optionsChanged, worker_, &BmapWorker::saveNcOptions);

    // NC window signal
    connect(ncWindow_, &NcWindow::cncChanged, this, [this](int val) {
        settings_.setLastCnc(val);
        QMetaObject::invokeMethod(worker_, "setCnc", Qt::QueuedConnection,
                                  Q_ARG(uint8_t, static_cast<uint8_t>(val)));
    });

    // Mode window signals
    connect(modeWindow_, &ModeWindow::activateMode, this, [this](const QString& name) {
        QMetaObject::invokeMethod(worker_, "activateMode", Qt::QueuedConnection,
                                  Q_ARG(QString, name));
    });
    connect(modeWindow_, &ModeWindow::saveMode, this,
            [this](uint8_t idx, const QString& name, uint8_t cnc,
                   uint8_t spatial, bool wind, bool anc) {
        QMetaObject::invokeMethod(worker_, "saveMode", Qt::QueuedConnection,
                                  Q_ARG(uint8_t, idx), Q_ARG(QString, name),
                                  Q_ARG(uint8_t, cnc), Q_ARG(uint8_t, spatial),
                                  Q_ARG(bool, wind), Q_ARG(bool, anc));
    });
    connect(modeWindow_, &ModeWindow::createMode, this,
            [this](const QString& name, uint8_t cnc,
                   uint8_t spatial, bool wind, bool anc) {
        // idx=255 signals "create new"
        QMetaObject::invokeMethod(worker_, "saveMode", Qt::QueuedConnection,
                                  Q_ARG(uint8_t, uint8_t(255)), Q_ARG(QString, name),
                                  Q_ARG(uint8_t, cnc), Q_ARG(uint8_t, spatial),
                                  Q_ARG(bool, wind), Q_ARG(bool, anc));
    });
    connect(modeWindow_, &ModeWindow::deleteMode, this, [this](const QString& name) {
        QMetaObject::invokeMethod(worker_, "deleteMode", Qt::QueuedConnection,
                                  Q_ARG(QString, name));
    });

    workerThread_.start();

    // Poll status. Skip while the worker is busy so a reconnect (with its
    // settle delay + retries) doesn't get trailed by a queued refresh that
    // fires immediately after it completes.
    connect(pollTimer_, &QTimer::timeout, this, [this] {
        if (!lastState_.connected || workerBusy_) return;
        QMetaObject::invokeMethod(worker_, "refresh", Qt::QueuedConnection);
    });
    pollTimer_->start(settings_.pollInterval() * 1000);

    // When the user opens the tray menu while disconnected, try to (re)connect.
    // BT drop/reconnect while the app sits in the tray would otherwise leave
    // us dormant since the poll timer only ticks on a live connection.
    connect(menu_, &QMenu::aboutToShow, this, [this] {
        if (lastState_.connected || reconnectInFlight_) return;
        qCInfo(lcTray) << "menu opened while disconnected; attempting reconnect to"
                       << settings_.lastMac();
        reconnectInFlight_ = true;
        QMetaObject::invokeMethod(worker_, "connectDevice", Qt::QueuedConnection,
                                  Q_ARG(QString, settings_.lastMac()),
                                  Q_ARG(QString, settings_.lastDeviceType()),
                                  Q_ARG(bool, false));  // silent: don't popup on failure
    });

    // Auto-connect on startup
    if (settings_.autoConnect()) {
        qCInfo(lcTray) << "auto-connect on startup to" << settings_.lastMac();
        QMetaObject::invokeMethod(worker_, "connectDevice", Qt::QueuedConnection,
                                  Q_ARG(QString, settings_.lastMac()),
                                  Q_ARG(QString, settings_.lastDeviceType()),
                                  Q_ARG(bool, false));  // silent: don't popup on failure
    }
}

TrayIcon::~TrayIcon() {
    workerThread_.quit();
    workerThread_.wait();
    delete menu_;
    delete ncWindow_;
    delete eqWindow_;
    delete helpWindow_;
    delete modeWindow_;
    delete dialogAnchor_;
}

void TrayIcon::buildMenu() {
    for (const QString& problem : HelpContent::shared().errors())
        qCWarning(lcTray) << "help.md:" << problem;
    menu_->setToolTipsVisible(true);

    // ── Header ──────────────────────────────────────────────────────────────
    // Device name is a submenu so we can hang actions (Rename...) off it.
    headerMenu_ = menu_->addMenu("Bose Headphones");
    headerMenu_->setToolTipsVisible(true);
    QFont boldFont = headerMenu_->menuAction()->font();
    boldFont.setBold(true);
    headerMenu_->menuAction()->setFont(boldFont);

    renameAction_ = headerMenu_->addAction("Rename...", this, [this] {
        if (!lastState_.connected) return;
        bool ok = false;
        // Parent the dialog to dialogAnchor_ rather than nullptr. QInputDialog
        // creates a top-level modal QDialog (xdg_toplevel on Wayland), so the
        // xdg_popup parenting constraint that bit us for QMenu::popup() does
        // not apply here — but giving Qt a real QWidget parent gives us a
        // proper object tree and sidesteps any future compositor ambiguity.
        QString name = QInputDialog::getText(
            dialogAnchor_, "Rename Headphones",
            "New name:", QLineEdit::Normal,
            lastState_.deviceName, &ok);
        if (!ok) return;
        name = name.trimmed();
        if (name.isEmpty() || name == lastState_.deviceName) return;
        if (name.toUtf8().size() > static_cast<int>(bmap::MAX_NAME_BYTES)) {
            QMessageBox::warning(dialogAnchor_, "Rename Headphones",
                QString("Name must be at most %1 bytes of UTF-8.").arg(static_cast<int>(bmap::MAX_NAME_BYTES)));
            return;
        }
        qCInfo(lcTray) << "user renaming headphones to" << name;
        QMetaObject::invokeMethod(worker_, "setName", Qt::QueuedConnection,
                                  Q_ARG(QString, name));
    });
    renameAction_->setEnabled(false);
    setHelpTip(headerMenu_->menuAction(), "menu.device");
    setHelpTip(renameAction_, "menu.rename");

    batteryAction_ = menu_->addAction("Battery: --");
    setHelpTip(batteryAction_, "menu.battery");

    // About submenu
    aboutMenu_ = menu_->addMenu("About");
    aboutMenu_->setToolTipsVisible(true);
    setHelpTip(aboutMenu_->menuAction(), "menu.about");
    firmwareAction_ = aboutMenu_->addAction("Firmware: --");
    firmwareAction_->setEnabled(false);
    setHelpTip(firmwareAction_, "menu.firmware");
    macAction_ = aboutMenu_->addAction("MAC: --");
    macAction_->setEnabled(false);
    setHelpTip(macAction_, "menu.mac");
    aboutMenu_->addSeparator();
    auto* aboutAction = aboutMenu_->addAction("About bosectl-qt...", this, [this] {
        QMessageBox about(QMessageBox::NoIcon, "About bosectl-qt",
            QString("<h3>bosectl-qt</h3>"
                    "<p>A Qt6 system tray application for controlling "
                    "Bose headphones over Bluetooth via the BMAP protocol.</p>"
                    "<p>Version 0.8.0</p>"
                    "<p>Built on the <a href=\"https://github.com/aaronsb/bosectl\">bosectl</a> "
                    "reverse-engineered BMAP library.</p>"
                    "<p>By Aaron Bockelie &lt;<a href=\"mailto:aaronsb@gmail.com\">"
                    "aaronsb@gmail.com</a>&gt;</p>"
                    "<p><a href=\"https://github.com/aaronsb/bosectl-qt\">"
                    "github.com/aaronsb/bosectl-qt</a></p>"),
            QMessageBox::Ok);
        about.setIconPixmap(QIcon(":/bosectl-qt.svg").pixmap(64, 64));
        about.setTextFormat(Qt::RichText);
        about.setTextInteractionFlags(Qt::TextBrowserInteraction);
        about.exec();
    });
    setHelpTip(aboutAction, "menu.about");

    // ── Help (opens window) ─────────────────────────────────────────────────
    auto* helpAction = menu_->addAction("Help...", this, [this] {
        if (!helpWindow_) helpWindow_ = new HelpWindow;
        helpWindow_->show();
        helpWindow_->raise();
        helpWindow_->activateWindow();
    });
    setHelpTip(helpAction, "menu.help");

    menu_->addSeparator();

    // ── Noise Cancellation (opens window) ──────────────────────────────────
    ncAction_ = menu_->addAction("Noise Cancellation...", this, [this] {
        if (!ncWindow_->isVisible()) {
            ncWindow_->setValue(lastState_.cncLevel);
            if (lastState_.controls.testFlag(DeviceState::NoisePresets)) {
                ncWindow_->setOptions({});
                QMetaObject::invokeMethod(worker_, "fetchNcOptions", Qt::QueuedConnection);
            }
        }
        ncWindow_->show();
        ncWindow_->raise();
        ncWindow_->activateWindow();
    });
    setHelpTip(ncAction_, "menu.noise-cancellation");

    // ── Mode (opens window) ─────────────────────────────────────────────────
    modesAction_ = menu_->addAction("Modes...", this, [this] {
        // Fetch fresh mode data when opening
        QMetaObject::invokeMethod(worker_, "fetchModeDetails", Qt::QueuedConnection);
        modeWindow_->show();
        modeWindow_->raise();
        modeWindow_->activateWindow();
    });
    setHelpTip(modesAction_, "menu.modes");

    // ── Equalizer (opens window) ────────────────────────────────────────────
    eqAction_ = menu_->addAction("Equalizer...", this, [this] {
        eqWindow_->show();
        eqWindow_->raise();
        eqWindow_->activateWindow();
    });
    setHelpTip(eqAction_, "menu.equalizer");

    // ── Spatial audio submenu ───────────────────────────────────────────────
    spatialMenu_ = menu_->addMenu("Spatial Audio");
    spatialMenu_->setToolTipsVisible(true);
    setHelpTip(spatialMenu_->menuAction(), "menu.spatial");
    spatialGroup_ = new QActionGroup(this);
    spatialGroup_->setExclusive(true);
    for (const auto& [label, value] : std::vector<std::pair<QString, QString>>{
             {"Off", "off"}, {"Room", "room"}, {"Head Tracking", "head"}}) {
        auto* a = spatialMenu_->addAction(label);
        a->setCheckable(true);
        a->setData(value);
        setHelpTip(a, "menu.spatial." + value);
        spatialGroup_->addAction(a);
    }
    connect(spatialGroup_, &QActionGroup::triggered, this, &TrayIcon::onSpatialSelected);

    // ── Sidetone submenu ────────────────────────────────────────────────────
    sidetoneMenu_ = menu_->addMenu("Sidetone");
    sidetoneMenu_->setToolTipsVisible(true);
    setHelpTip(sidetoneMenu_->menuAction(), "menu.sidetone");
    sidetoneGroup_ = new QActionGroup(this);
    sidetoneGroup_->setExclusive(true);
    for (const auto& [label, value] : std::vector<std::pair<QString, QString>>{
             {"Off", "off"}, {"Low", "low"}, {"Medium", "medium"}, {"High", "high"}}) {
        auto* a = sidetoneMenu_->addAction(label);
        a->setCheckable(true);
        a->setData(value);
        setHelpTip(a, "menu.sidetone." + value);
        sidetoneGroup_->addAction(a);
    }
    connect(sidetoneGroup_, &QActionGroup::triggered, this, &TrayIcon::onSidetoneSelected);

    menu_->addSeparator();

    // ── Toggles ─────────────────────────────────────────────────────────────
    ancAction_ = menu_->addAction("Noise Cancellation (ANC)");
    ancAction_->setCheckable(true);
    setHelpTip(ancAction_, "menu.anc");
    connect(ancAction_, &QAction::toggled, this, &TrayIcon::onAncToggled);

    windAction_ = menu_->addAction("Wind Block");
    windAction_->setCheckable(true);
    setHelpTip(windAction_, "menu.wind-block");
    connect(windAction_, &QAction::toggled, this, &TrayIcon::onWindToggled);

    multipointAction_ = menu_->addAction("Multipoint");
    multipointAction_->setCheckable(true);
    setHelpTip(multipointAction_, "menu.multipoint");
    connect(multipointAction_, &QAction::toggled, this, &TrayIcon::onMultipointToggled);

    autoPauseAction_ = menu_->addAction("Auto-Pause");
    autoPauseAction_->setCheckable(true);
    setHelpTip(autoPauseAction_, "menu.auto-pause");
    connect(autoPauseAction_, &QAction::toggled, this, &TrayIcon::onAutoPauseToggled);

    menu_->addSeparator();

    // ── Connection ──────────────────────────────────────────────────────────
    connectAction_ = menu_->addAction("Connect", this, &TrayIcon::onConnectClicked);
    powerOffAction_ = menu_->addAction("Power Off", this, &TrayIcon::onPowerOffClicked);
    powerOffAction_->setEnabled(false);
    setHelpTip(connectAction_, "menu.connect");
    setHelpTip(powerOffAction_, "menu.power-off");

    menu_->addSeparator();

    // ── Session ─────────────────────────────────────────────────────────────
    startOnLoginAction_ = menu_->addAction("Start on Login");
    startOnLoginAction_->setCheckable(true);
    startOnLoginAction_->setChecked(Autostart::isEnabled());
    // The help sentence, then the file the checkbox writes.
    const QString loginTip = HelpContent::shared().tooltip("menu.start-on-login");
    startOnLoginAction_->setToolTip(loginTip.isEmpty()
        ? Autostart::entryPath()
        : loginTip + '\n' + Autostart::entryPath());
    connect(startOnLoginAction_, &QAction::toggled, this, &TrayIcon::onStartOnLoginToggled);
    // Re-read on every open: System Settings → Autostart can remove the entry
    // behind our back.
    connect(menu_, &QMenu::aboutToShow, this, [this] {
        QSignalBlocker block(startOnLoginAction_);
        startOnLoginAction_->setChecked(Autostart::isEnabled());
    });

    setHelpTip(menu_->addAction("Quit", qApp, &QApplication::quit), "menu.quit");
}

void TrayIcon::refresh() {
    QMetaObject::invokeMethod(worker_, "refresh", Qt::QueuedConnection);
}

// ── Slots ───────────────────────────────────────────────────────────────────

void TrayIcon::onStartOnLoginToggled(bool checked) {
    const QString exec = Autostart::execFor(QCoreApplication::applicationFilePath());
    if (Autostart::setEnabled(checked, exec)) {
        qCInfo(lcTray) << "start on login" << (checked ? "enabled:" : "disabled:")
                       << Autostart::entryPath();
        return;
    }
    qCWarning(lcTray) << "could not update autostart entry" << Autostart::entryPath();
    QSignalBlocker block(startOnLoginAction_);
    startOnLoginAction_->setChecked(Autostart::isEnabled());
    QMessageBox::warning(dialogAnchor_, "Start on Login",
        QString("Could not %1 %2")
            .arg(checked ? "write" : "remove", Autostart::entryPath()));
}

void TrayIcon::onStatusReady(DeviceState state) {
    const bool wasConnected = lastState_.connected;
    const auto previousControls = lastState_.controls;
    lastState_ = state;
    reconnectInFlight_ = false;

    if (state.connected != wasConnected)
        setIcon(QIcon(state.connected ? ":/bosectl-qt.svg" : ":/bosectl-qt-unavailable.svg"));

    if (state.connected && !wasConnected) {
        qCInfo(lcTray) << "connected:" << state.deviceName
                       << "fw" << state.firmware
                       << "battery" << state.battery << "%";
    } else if (!state.connected && wasConnected) {
        qCInfo(lcTray) << "device is now disconnected";
    } else if (state.connected) {
        qCDebug(lcTray) << "status update: battery" << state.battery
                        << "mode" << state.mode;
    }

    if (!state.connected) {
        powerOffAction_->setVisible(true);
        ncWindow_->close();
        eqWindow_->close();
        modeWindow_->close();
        headerMenu_->setTitle("Bose Headphones (disconnected)");
        renameAction_->setEnabled(false);
        batteryAction_->setText("Battery: --");
        firmwareAction_->setText("Firmware: --");
        macAction_->setText("MAC: --");
        connectAction_->setText("Connect");
        powerOffAction_->setEnabled(false);
        if (batteryProvider_) batteryProvider_->clear();
        updateTooltip();
        return;
    }

    // Publish battery via BlueZ so system indicators (UPower → GNOME/KDE)
    // see the reading. Safe to call every update: idempotent for identical
    // values and handles device-change transitions internally.
    if (batteryProvider_) batteryProvider_->publish(state.mac, state.deviceType, state.battery);

    // Save settings
    settings_.setLastMac(state.mac);
    settings_.setLastDeviceType(state.deviceType);
    settings_.setLastCnc(state.cncLevel);
    settings_.setLastMode(state.mode);
    settings_.setEqBass(state.eq.bass);
    settings_.setEqMid(state.eq.mid);
    settings_.setEqTreble(state.eq.treble);
    settings_.setLastSidetone(state.sidetone);
    settings_.setLastSpatial(state.spatial);

    headerMenu_->setTitle(state.deviceName);
    renameAction_->setEnabled(true);

    if (state.battery <= 15)
        batteryAction_->setText(QString("Battery: %1% \u26a0").arg(state.battery));
    else
        batteryAction_->setText(QString("Battery: %1%").arg(state.battery));

    firmwareAction_->setText(QString("Firmware: %1").arg(state.firmware));
    macAction_->setText(QString("MAC: %1").arg(state.mac));

    const auto controls = state.controls;
    if (controls != previousControls || !wasConnected) {
        ncAction_->setVisible(controls.testFlag(DeviceState::Level));
        modesAction_->setVisible(controls.testFlag(DeviceState::Modes));
        eqAction_->setVisible(controls.testFlag(DeviceState::Equalizer));
        sidetoneMenu_->menuAction()->setVisible(controls.testFlag(DeviceState::Sidetone));
        spatialMenu_->menuAction()->setVisible(controls.testFlag(DeviceState::WindAndSpatial));
        ancAction_->setVisible(controls.testFlag(DeviceState::Anc));
        windAction_->setVisible(controls.testFlag(DeviceState::WindAndSpatial));
        multipointAction_->setVisible(controls.testFlag(DeviceState::Multipoint));
        multipointAction_->setEnabled(controls.testFlag(DeviceState::ToggleMultipoint));
        autoPauseAction_->setVisible(controls.testFlag(DeviceState::AutoPause));
        powerOffAction_->setVisible(controls.testFlag(DeviceState::PowerOff));
        modeWindow_->setCapabilities(controls.testFlag(DeviceState::EditModes),
                                     controls.testFlag(DeviceState::Anc));
        ncWindow_->configure(controls.testFlag(DeviceState::Anc),
                             controls.testFlag(DeviceState::WindAndSpatial),
                             controls.testFlag(DeviceState::NoisePresets));
    }

    // NC window (only when not visible, to avoid fighting the user)
    if (!ncWindow_->isVisible()) {
        ncWindow_->setMaximum(state.cncMax);
        ncWindow_->setValue(state.cncLevel);
    }

    // Sidetone
    for (auto* a : sidetoneGroup_->actions())
        a->setChecked(a->data().toString() == state.sidetone);

    // Spatial
    for (auto* a : spatialGroup_->actions())
        a->setChecked(a->data().toString() == state.spatial);

    // Toggles
    ancAction_->blockSignals(true);
    ancAction_->setChecked(state.ancEnabled);
    ancAction_->blockSignals(false);

    windAction_->blockSignals(true);
    windAction_->setChecked(state.windBlock);
    windAction_->blockSignals(false);

    multipointAction_->blockSignals(true);
    multipointAction_->setChecked(state.multipoint);
    multipointAction_->blockSignals(false);

    autoPauseAction_->blockSignals(true);
    autoPauseAction_->setChecked(state.autoPause);
    autoPauseAction_->blockSignals(false);

    connectAction_->setText("Reconnect");
    powerOffAction_->setEnabled(true);

    // EQ window (only when not actively editing)
    if (!eqWindow_->isVisible()) {
        eqWindow_->setCurrentEq(state.eq.bass, state.eq.mid, state.eq.treble);
        eqWindow_->setSavedEq(state.eq.bass, state.eq.mid, state.eq.treble);
    }

    updateTooltip();
}

QStringList TrayIcon::statusLines() const {
    if (!lastState_.connected) {
        return {workerBusy_ ? QStringLiteral("Connecting…")
                            : QStringLiteral("Disconnected")};
    }

    const DeviceState& s = lastState_;

    auto signedNum = [](int v) {
        return v > 0 ? QString("+%1").arg(v)
             : v < 0 ? QString::number(v)
                     : QString("0");
    };

    auto cap = [](QString v) {
        if (v.isEmpty()) return QString("—");
        v[0] = v[0].toUpper();
        return v;
    };

    QStringList lines;
    lines << QString("%1 — %2%%3")
                 .arg(s.deviceName)
                 .arg(s.battery)
                 .arg(workerBusy_ ? QStringLiteral(" · working…") : QString());
    const auto controls = s.controls;
    if (controls.testFlag(DeviceState::Modes))
        lines << QString("Mode: %1").arg(s.mode.isEmpty() ? QStringLiteral("—") : s.mode);

    QStringList noise;
    const bool hasAnc = controls.testFlag(DeviceState::Anc);
    if (hasAnc) noise << QString("ANC: %1").arg(s.ancEnabled ? "on" : "off");
    if (controls.testFlag(DeviceState::Level) && (!hasAnc || s.ancEnabled))
        noise << QString("NC %1/%2").arg(s.cncLevel).arg(s.cncMax);
    if (controls.testFlag(DeviceState::WindAndSpatial))
        noise << QString("Wind: %1").arg(s.windBlock ? "on" : "off");
    if (!noise.isEmpty()) lines << noise.join(" · ");

    if (controls.testFlag(DeviceState::WindAndSpatial))
        lines << QString("Spatial: %1").arg(cap(s.spatial));
    if (controls.testFlag(DeviceState::Equalizer))
        lines << QString("EQ: B %1 · M %2 · T %3")
                     .arg(signedNum(s.eq.bass), signedNum(s.eq.mid), signedNum(s.eq.treble));
    QStringList features;
    if (controls.testFlag(DeviceState::Sidetone))
        features << QString("Sidetone: %1").arg(cap(s.sidetone));
    if (controls.testFlag(DeviceState::Multipoint))
        features << QString("Multipoint: %1").arg(s.multipoint ? "on" : "off");
    if (controls.testFlag(DeviceState::AutoPause))
        features << QString("Auto-pause: %1").arg(s.autoPause ? "on" : "off");
    if (!features.isEmpty()) lines << features.join(" · ");
    return lines;
}

void TrayIcon::updateTooltip() {
    setToolTip(statusLines().join(QChar('\n')));
}

void TrayIcon::showStatusNotification() {
    const auto lines = statusLines();
    if (lines.isEmpty()) return;
    // First line (device name + battery) is the title; the rest is the body.
    // Notification daemons render the body as markup; device-supplied names
    // and mode names must not be able to inject tags.
    const QString title = lines.first().toHtmlEscaped();
    const QString body = lines.mid(1).join(QChar('\n')).toHtmlEscaped();
    showMessage(title, body, QSystemTrayIcon::NoIcon, 5000);
}

void TrayIcon::onModesReady(QStringList) {
    // No longer used for the simple list; mode window uses modeDetailsReady
}

void TrayIcon::onModeDetailsReady(QList<ModeInfo> modes, uint8_t activeIdx) {
    modeWindow_->setModes(modes, activeIdx);
}

void TrayIcon::onError(QString message) {
    qCWarning(lcTray) << "error:" << message;
    // Belt-and-suspenders: any terminal event of a connect attempt clears the
    // in-flight guard. Relying only on onStatusReady would silently leak the
    // flag if a future code path ever emitted error() without a trailing
    // statusReady().
    reconnectInFlight_ = false;
    showMessage("bosectl", message, QSystemTrayIcon::Warning, 3000);
}

void TrayIcon::onDisconnected() {
    qCInfo(lcTray) << "disconnected signal from worker";
    onStatusReady(DeviceState{});
}

void TrayIcon::onSidetoneSelected(QAction* action) {
    auto val = action->data().toString();
    settings_.setLastSidetone(val);
    QMetaObject::invokeMethod(worker_, "setSidetone", Qt::QueuedConnection,
                              Q_ARG(QString, val));
}

void TrayIcon::onSpatialSelected(QAction* action) {
    auto val = action->data().toString();
    settings_.setLastSpatial(val);
    QMetaObject::invokeMethod(worker_, "setSpatial", Qt::QueuedConnection,
                              Q_ARG(QString, val));
}

void TrayIcon::onAncToggled(bool checked) {
    QMetaObject::invokeMethod(worker_, "setAnc", Qt::QueuedConnection,
                              Q_ARG(bool, checked));
}

void TrayIcon::onWindToggled(bool checked) {
    QMetaObject::invokeMethod(worker_, "setWind", Qt::QueuedConnection,
                              Q_ARG(bool, checked));
}

void TrayIcon::onMultipointToggled(bool checked) {
    QMetaObject::invokeMethod(worker_, "setMultipoint", Qt::QueuedConnection,
                              Q_ARG(bool, checked));
}

void TrayIcon::onAutoPauseToggled(bool checked) {
    QMetaObject::invokeMethod(worker_, "setAutoPause", Qt::QueuedConnection,
                              Q_ARG(bool, checked));
}

void TrayIcon::onConnectClicked() {
    qCInfo(lcTray) << "user clicked Connect; target" << settings_.lastMac();
    QMetaObject::invokeMethod(worker_, "connectDevice", Qt::QueuedConnection,
                              Q_ARG(QString, settings_.lastMac()),
                              Q_ARG(QString, settings_.lastDeviceType()),
                              Q_ARG(bool, true));  // loud: user asked, tell them if it fails
}

void TrayIcon::onPowerOffClicked() {
    qCInfo(lcTray) << "user clicked Power Off";
    QMetaObject::invokeMethod(worker_, "powerOff", Qt::QueuedConnection);
}
