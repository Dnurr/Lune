#include "rendersettingsdialog.h"

#include <QBoxLayout>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>

#include "engine/render/imagerender.h"

RenderSettingsDialog::RenderSettingsDialog(const RenderSettings &settings, const QSize &viewportPixels,
                                           const QString &scenePath, QWidget *parent)
    : QDialog(parent)
    , m_settings(settings)
{
    setWindowTitle("Render Settings");
    auto *layout = new QVBoxLayout(this);

    // Image
    auto *image = new QGroupBox("Image", this);
    auto *form = new QFormLayout(image);
    m_viewportSize = new QCheckBox(QStringLiteral("Viewport size (%1 x %2)").arg(viewportPixels.width()).arg(viewportPixels.height()),
                                   image);
    m_viewportSize->setChecked(settings.viewportSize);
    form->addRow(m_viewportSize);
    auto spin = [image](int value) {
        auto *s = new QSpinBox(image);
        s->setRange(RenderSettings::MinSize, RenderSettings::MaxSize);
        s->setSuffix(" px");
        s->setValue(value);
        return s;
    };
    m_width = spin(settings.width);
    m_height = spin(settings.height);
    auto *size = new QHBoxLayout;
    size->addWidget(m_width);
    size->addWidget(new QLabel("x", image));
    size->addWidget(m_height);
    form->addRow("Size", size);
    m_tracedSamples = new QSpinBox(image);
    m_tracedSamples->setRange(1, RenderSettings::MaxTracedSamples);
    m_tracedSamples->setValue(settings.tracedSamples);
    m_tracedSamples->setToolTip("With the viewport's shading on Traced: the samples per pixel of the final image");
    form->addRow("Traced samples", m_tracedSamples);
    m_tracedClamp = new QDoubleSpinBox(image);
    m_tracedClamp->setRange(0.0, 1e6);
    m_tracedClamp->setDecimals(1);
    m_tracedClamp->setSpecialValueText("Off");
    m_tracedClamp->setValue(settings.tracedClamp);
    m_tracedClamp->setToolTip("The traced render: the most light one path may bring after its first bounce, against "
                              "fireflies (Off: the exact render)");
    form->addRow("Traced clamp", m_tracedClamp);
    m_tracedFilterGlossy = new QDoubleSpinBox(image);
    m_tracedFilterGlossy->setRange(0.0, 1.0);
    m_tracedFilterGlossy->setDecimals(2);
    m_tracedFilterGlossy->setSingleStep(0.05);
    m_tracedFilterGlossy->setSpecialValueText("Off");
    m_tracedFilterGlossy->setValue(settings.tracedFilterGlossy);
    m_tracedFilterGlossy->setToolTip("The traced render: after a diffuse bounce, surfaces count as at least this rough, "
                                     "against the fireflies of light reflected by mirrors (Off: the exact render)");
    form->addRow("Traced glossy filter", m_tracedFilterGlossy);
    m_tracedDenoise = new QCheckBox("Denoise traced images", image);
    m_tracedDenoise->setChecked(settings.tracedDenoise);
    m_tracedDenoise->setToolTip("With the viewport's shading on Traced: the final image is denoised (Intel Open Image "
                                "Denoise) once it has its samples");
    form->addRow(m_tracedDenoise);
    m_tracedPhotons = new QSpinBox(image);
    m_tracedPhotons->setRange(0, RenderSettings::MaxTracedPhotons);
    m_tracedPhotons->setSingleStep(65536);
    m_tracedPhotons->setSpecialValueText("Off");
    m_tracedPhotons->setValue(settings.tracedPhotons);
    m_tracedPhotons->setToolTip("The traced render: photons shot through the glass per sample, for its caustics (Off: "
                                "caustics only from the paths)");
    form->addRow("Caustic photons", m_tracedPhotons);
    m_tracedPhotonRadius = new QDoubleSpinBox(image);
    m_tracedPhotonRadius->setRange(0.0, 1e4);
    m_tracedPhotonRadius->setDecimals(3);
    m_tracedPhotonRadius->setSingleStep(0.005);
    m_tracedPhotonRadius->setSpecialValueText("Auto");
    m_tracedPhotonRadius->setValue(settings.tracedPhotonRadius);
    m_tracedPhotonRadius->setToolTip("The traced render: how far from a point its caustic photons are gathered at the "
                                     "first sample (it shrinks with the samples; Auto: from the glass's size)");
    form->addRow("Photon radius", m_tracedPhotonRadius);
    auto *sky = new QLabel("Background: as the viewport's Sky toggle shows it", image);
    sky->setEnabled(false);
    form->addRow(sky);
    layout->addWidget(image);

    // Output
    auto *output = new QGroupBox("Output", this);
    auto *outputRow = new QHBoxLayout(output);
    m_folder = new QLineEdit(settings.folder, output);
    RenderSettings defaults = settings;
    defaults.folder.clear();
    m_folder->setPlaceholderText(defaults.outputFolder(scenePath));
    m_folder->setToolTip("Folder of the images: empty for \"renders\" next to the scene; relative to the scene's folder");
    auto *browse = new QPushButton("Browse...", output);
    connect(browse, &QPushButton::clicked, this, [this, scenePath] {
        const QString dir = QFileDialog::getExistingDirectory(this, "Render Folder", this->settings().outputFolder(scenePath));
        if (!dir.isEmpty())
            m_folder->setText(dir);
    });
    outputRow->addWidget(m_folder, 1);
    outputRow->addWidget(browse);
    layout->addWidget(output);

    // Passes (F6)
    auto *passes = new QGroupBox("Render Passes (F6)", this);
    auto *grid = new QGridLayout(passes);
    int i = 0;
    for (const ImagePass &p : imagePasses()) {
        auto *box = new QCheckBox(p.title, passes);
        box->setChecked(settings.passes.contains(p.id));
        if (p.view.debug != DebugView::None)
            box->setToolTip(p.view.debug == DebugView::DirectOnly
                                ? "The scene lights only: no environment light, no emission"
                                : "Data, not an image: written without exposure or tonemapping");
        grid->addWidget(box, i / 2, i % 2);
        m_passes.insert(p.id, box);
        ++i;
    }
    layout->addWidget(passes);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    connect(m_viewportSize, &QCheckBox::toggled, this, &RenderSettingsDialog::updateEnabled);
    updateEnabled();
}

void RenderSettingsDialog::updateEnabled()
{
    m_width->setEnabled(!m_viewportSize->isChecked());
    m_height->setEnabled(!m_viewportSize->isChecked());
}

RenderSettings RenderSettingsDialog::settings() const
{
    RenderSettings s = m_settings;
    s.viewportSize = m_viewportSize->isChecked();
    s.width = m_width->value();
    s.height = m_height->value();
    s.tracedSamples = m_tracedSamples->value();
    s.tracedClamp = float(m_tracedClamp->value());
    s.tracedFilterGlossy = float(m_tracedFilterGlossy->value());
    s.tracedDenoise = m_tracedDenoise->isChecked();
    s.tracedPhotons = m_tracedPhotons->value();
    s.tracedPhotonRadius = float(m_tracedPhotonRadius->value());
    s.folder = m_folder->text().trimmed();
    s.passes.clear();
    for (const ImagePass &p : imagePasses()) // in the passes' order
        if (m_passes.value(p.id)->isChecked())
            s.passes.append(p.id);
    return s;
}
