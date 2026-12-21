#pragma once

#include "NcOptions.h"
#include <QCheckBox>
#include <QSpinBox>
#include <QWidget>
#include <QSlider>
#include <QLabel>
#include <QPushButton>
#include <QHBoxLayout>
#include <QVBoxLayout>

class NcWindow : public QWidget {
    Q_OBJECT

public:
    explicit NcWindow(QWidget* parent = nullptr);

    void configure(bool anc, bool wind, bool presets);
    void setOptions(NcOptions options);
    void setValue(int val);
    void levelApplied(int level) { originalLevel_ = level; }
    void setMaximum(int max);
    void setBusy(bool busy);

signals:
    void cncChanged(int value);
    void optionsChanged(NcOptions changes);

private:
    QLabel* hint_;
    QWidget* options_;
    std::array<QSpinBox*, 3> steps_;
    QCheckBox* remember_;
    NcOptions original_;
    int originalLevel_ = 0;
    QSlider* slider_;
    QLabel* valueLabel_;
    QLabel* statusLabel_;
};
