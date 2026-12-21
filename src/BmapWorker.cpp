#include "BmapWorker.h"

#include <algorithm>

DeviceState::Controls DeviceState::controlsFor(const bmap::DeviceConfig& c) {
    Controls available;
    if (c.cnc) available |= Level;
    if (c.supports_anc_toggle) available |= Anc;
    if (c.audio_settings || c.build_mode_config) available |= WindAndSpatial;
    if (c.current_mode && c.get_all_modes) available |= Modes;
    if (c.build_mode_config && !c.editable_slots.empty()) available |= EditModes;
    if (c.eq) available |= Equalizer;
    if (c.sidetone) available |= Sidetone;
    if (c.multipoint) {
        available |= Multipoint;
        if (std::find(c.read_only.begin(), c.read_only.end(), *c.multipoint) == c.read_only.end())
            available |= ToggleMultipoint;
    }
    if (c.auto_pause) available |= AutoPause;
    if (c.power) available |= PowerOff;
    if (c.cnc_presets && c.cnc_persist) available |= NoisePresets;
    return available;
}

void BmapWorker::fetchNcOptions() {
    saveNcOptions({});
}

void BmapWorker::saveNcOptions(NcOptions changes) {
    BusyGuard guard(this);
    std::lock_guard lock(mutex_);
    if (!conn_ || !conn_->config().cnc_presets || !conn_->config().cnc_persist) return;
    try {
        if (changes.presets) {
            const auto& p = *changes.presets;
            conn_->set_cnc_presets(p[0], p[1], p[2]);
        }
        if (changes.remember) conn_->set_cnc_persist(*changes.remember);
    } catch (const std::exception& e) {
        emit error(QString::fromStdString(e.what()));
    }

    // Read back both settings even if one of the writes failed.
    try {
        auto presets = conn_->cnc_presets();
        if (*std::max_element(presets.begin(), presets.end()) > 10)
            throw std::runtime_error("Invalid noise cancellation preset");
        emit ncOptionsReady({presets, conn_->cnc_persist()});
    } catch (const std::exception& e) {
        emit ncOptionsReady({});
        emit error(QString::fromStdString(e.what()));
    }
}
