#include <QApplication>
#include <QIcon>

#include "frontend/core/batchrender.h"
#include "frontend/editor.h"
#include "frontend/frameanimationdriver.h"
#include "frontend/theme/theme.h"
#include "engine/render/vkraytracing.h"

int main(int argc, char *argv[]) {
    QApplication app(argc, argv);
    // Where QSettings keeps the editor layout (on Windows: HKEY_CURRENT_USER\Software\Lune\Lune).
    QApplication::setOrganizationName(QStringLiteral("Lune"));
    QApplication::setApplicationName(QStringLiteral("Lune"));
    // Every window's icon (title bar, taskbar, Alt+Tab): the sizes of assets/app.ico.
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/app.ico")));
#ifdef LUNE_VULKAN_RT
    // The viewport's Vulkan device with ray queries (VK_LAYER_LUNE_ray_tracing): the traced
    // shading on the RT cores in the viewport too.
    VkRayTracing::enableViewportLayer();
#endif

    // "Lune.exe --render scene.lune [image.png]": the scene's image, without the editor.
    const QStringList args = QApplication::arguments();
    if (args.size() > 1 && args.at(1) == QLatin1String("--render"))
        return renderFromCommandLine(args.mid(2));
    // "Lune.exe --list-gpus": the GPUs --render --gpu N can render on (a render farm).
    if (args.size() > 1 && args.at(1) == QLatin1String("--list-gpus"))
        return listGpusFromCommandLine();
    // "Lune.exe --export-mitsuba scene.lune folder": the scene for Mitsuba 3 (a path-traced reference).
    if (args.size() > 1 && args.at(1) == QLatin1String("--export-mitsuba"))
        return exportMitsubaFromCommandLine(args.mid(2));
    // "Lune.exe --export-sim scene.lune --vdb folder --abc file.abc": the simulations for Houdini, Blender.
    if (args.size() > 1 && args.at(1) == QLatin1String("--export-sim"))
        return exportSimulationFromCommandLine(args.mid(2));

    // Dark gray palette with a navy accent.
    // Surfaces are neutral grays (no hue); only the accent roles are blue/navy.
    // Floating panels use these grays with transparency + a blurred viewport behind
    // (see Theme "glass" tokens and Viewport::setGlassRects).
    Theme::Palette p;

    // Accent (navy): light tone for text/indicators, deep navy for filled containers
    p.primary = QColor("#8FB0F2");
    p.onPrimary = QColor("#0D2452");
    p.primaryContainer = QColor("#1F3B73");
    p.onPrimaryContainer = QColor("#D9E3FF");

    // Secondary (muted navy): selected/checked states
    p.secondaryContainer = QColor("#24324F");
    p.onSecondaryContainer = QColor("#D5DEF5");

    // Surfaces, from darkest to lightest (backgrounds, menus, panels, raised elements)
    p.surfaceContainerLowest = QColor("#0E0E10");
    p.surface = QColor("#131315");
    p.surfaceContainerLow = QColor("#18181B");
    p.surfaceContainer = QColor("#1D1D21");
    p.surfaceContainerHigh = QColor("#26262B");
    p.surfaceContainerHighest = QColor("#303036");

    // Text on surfaces
    p.onSurface = QColor("#E4E4E8");
    p.onSurfaceVariant = QColor("#B4B4BC");

    // Borders and dividers
    p.outline = QColor("#85858F");
    p.outlineVariant = QColor("#36363D");

    // Tooltips
    p.inverseSurface = QColor("#E4E4E8");
    p.inverseOnSurface = QColor("#232327");

    // Errors
    p.error = QColor("#F2B8B5");
    p.onError = QColor("#601410");

    Theme::apply(app, p, true);

    Editor editor;
    editor.show();

    // UI animations advance with the window's frames, not on a timer of their own.
    FrameAnimationDriver animationDriver(editor.windowHandle());
    animationDriver.install();

    // "Lune.exe scene.lune" (or double-clicking an associated .lune file) opens it.
    if (args.size() > 1)
        editor.loadScene(args.at(1));

    return app.exec();
}
