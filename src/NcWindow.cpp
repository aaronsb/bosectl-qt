#include "NcWindow.h"

#include "HelpContent.h"
#include "Logging.h"

NcWindow::NcWindow(QWidget* parent)
    : QWidget(parent, Qt::Window)
{
    setWindowTitle("Noise Cancellation - bosectl");
    setFixedWidth(300);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(16, 12, 16, 12);
    root->setSpacing(12);

    auto* title = new QLabel("Noise Cancellation");
    QFont f = title->font();
    f.setBold(true);
    title->setFont(f);
    title->setAlignment(Qt::AlignCenter);
    root->addWidget(title);

    hint_ = new QLabel;
    hint_->setAlignment(Qt::AlignCenter);
    QFont hintFont = hint_->font();
    hintFont.setPointSize(hintFont.pointSize() - 1);
    hint_->setFont(hintFont);
    hint_->setStyleSheet("color: gray;");
    root->addWidget(hint_);

    // Endpoint labels above the slider
    auto* endpointRow = new QHBoxLayout;
    auto* minLabel = new QLabel("Max NC");
    minLabel->setAlignment(Qt::AlignLeft);
    auto* maxLabel = new QLabel("Ambient");
    maxLabel->setAlignment(Qt::AlignRight);
    endpointRow->addWidget(minLabel);
    endpointRow->addStretch();
    endpointRow->addWidget(maxLabel);
    root->addLayout(endpointRow);

    // Slider + big value label
    auto* sliderRow = new QHBoxLayout;
    slider_ = new QSlider(Qt::Horizontal);
    slider_->setRange(0, 10);
    slider_->setTickPosition(QSlider::TicksBelow);
    slider_->setTickInterval(1);

    valueLabel_ = new QLabel("0");
    valueLabel_->setMinimumWidth(32);
    valueLabel_->setAlignment(Qt::AlignCenter);
    QFont valFont = valueLabel_->font();
    valFont.setBold(true);
    valFont.setPointSize(valFont.pointSize() + 2);
    valueLabel_->setFont(valFont);

    sliderRow->addWidget(slider_, 1);
    sliderRow->addWidget(valueLabel_);
    root->addLayout(sliderRow);

    options_ = new QWidget;
    auto* optionsLayout = new QVBoxLayout(options_);
    optionsLayout->setContentsMargins(0, 0, 0, 0);
    auto* label = new QLabel("Noise control button presets");
    optionsLayout->addWidget(label);
    auto* levels = new QHBoxLayout;
    for (size_t i = 0; i < steps_.size(); ++i) {
        auto* step = new QSpinBox;
        step->setRange(0, 10);
        step->setAccessibleName(QString("Preset %1").arg(i + 1));
        step->setToolTip("Button cycle order, from 0 (Max NC) to 10 (Ambient).");
        steps_[i] = step;
        levels->addWidget(step);
    }
    optionsLayout->addLayout(levels);
    remember_ = new QCheckBox("Remember last level");
    remember_->setToolTip("Keep the last noise cancellation level after power off.");
    optionsLayout->addWidget(remember_);
    root->addWidget(options_);
    options_->hide();

    statusLabel_ = new QLabel;
    statusLabel_->setAlignment(Qt::AlignCenter);
    root->addWidget(statusLabel_);

    auto* btnRow = new QHBoxLayout;
    auto* applyBtn = new QPushButton("Apply");
    applyBtn->setDefault(true);
    btnRow->addWidget(applyBtn);
    btnRow->addStretch();
    auto* closeBtn = new QPushButton("Close");
    btnRow->addWidget(closeBtn);
    root->addLayout(btnRow);

    // Only update the visible label while dragging — never fire the network call
    connect(slider_, &QSlider::valueChanged, valueLabel_, [this](int v) {
        valueLabel_->setText(QString::number(v));
    });

    // Opening the dialog or editing one setting must not rewrite the others.
    connect(applyBtn, &QPushButton::clicked, this, [this] {
        qCInfo(lcUi) << "NC: apply clicked; level=" << slider_->value();
        if (!options_->isVisible() || slider_->value() != originalLevel_)
            emit cncChanged(slider_->value());
        if (!options_->isVisible() || !options_->isEnabled()) return;
        NcOptions changes;
        std::array<uint8_t, 3> steps;
        for (size_t i = 0; i < steps.size(); ++i)
            steps[i] = static_cast<uint8_t>(steps_[i]->value());
        if (steps != original_.presets) changes.presets = steps;
        if (remember_->isChecked() != original_.remember) changes.remember = remember_->isChecked();
        if (changes.presets || changes.remember) {
            options_->setEnabled(false);
            emit optionsChanged(changes);
        }
    });

    connect(closeBtn, &QPushButton::clicked, this, &QWidget::close);

    // Tooltips: first sentence of each control's help.md entry
    const HelpContent& help = HelpContent::shared();
    slider_->setToolTip(help.tooltip("nc.slider"));
    applyBtn->setToolTip(help.tooltip("nc.apply"));
}

void NcWindow::configure(bool anc, bool wind, bool presets) {
    hint_->setText(anc && wind ? "Requires ANC on and Wind Block off"
                   : anc ? "Requires ANC on" : wind ? "Requires Wind Block off" : "");
    hint_->setVisible(anc || wind);
    options_->setVisible(presets);
    setOptions({});
    adjustSize();
}

void NcWindow::setOptions(NcOptions options) {
    original_ = options;
    options_->setEnabled(options.presets.has_value() && options.remember.has_value());
    if (!options_->isEnabled()) return;
    for (size_t i = 0; i < steps_.size(); ++i)
        steps_[i]->setValue((*options.presets)[i]);
    remember_->setChecked(*options.remember);
}

void NcWindow::setValue(int val) {
    originalLevel_ = val;
    slider_->blockSignals(true);
    slider_->setValue(val);
    slider_->blockSignals(false);
    valueLabel_->setText(QString::number(val));
}

void NcWindow::setMaximum(int max) {
    slider_->setMaximum(max);
}

void NcWindow::setBusy(bool busy) {
    statusLabel_->setText(busy ? "Working..." : "");
}
