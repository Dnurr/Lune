#pragma once

#include <QElapsedTimer>
#include <QPoint>
#include <QRhiWidget>
#include <QSet>
#include <rhi/qrhi.h>
#include <functional>

#include "engine/render/camera.h"
#include "engine/render/renderer.h"
#include "gizmo.h"

class DisplaySettings;
class QMimeData;
class QUndoStack;
class StatsOverlay;
class Scene;
class Selection;

// Editor viewport: a thin widget around the engine's Renderer.
// It owns the camera, the gizmo and the mouse input, and tells the renderer where the
// glass panels are; all GPU work lives in engine/render.
//
// Backend: choose it with setApi(QRhiWidget::Api::...) before the widget is shown;
// otherwise the platform default is used (Direct3D 11 on Windows).
//
// Glass rectangles: every direct child widget with the dynamic property "glass" = true
// (the floating Panels set it) gets the blurred scene behind it, with rounded corners
// ("glassRadius" property, default 12). Moving/resizing/showing/hiding them redraws.
//
// Mouse:
//   left click        select the entity under the cursor (empty space = deselect)
//   left drag gizmo   move / rotate / scale the selection (one undo step per drag;
//                     right click during the drag cancels it). The center handle moves
//                     in the view plane (move) or scales uniformly (scale)
//   right drag        orbit,  middle drag = pan,  wheel = zoom
//
// Free camera (setCameraMode(CameraMode::Free)):
//   hold right button look around (cursor hidden), and meanwhile
//                     W/S forward/back, A/D left/right, E/Q up/down, Shift = faster,
//                     wheel = flying speed
//   wheel             move forward / back,  middle drag = pan
//
// Drag and drop: local files (from the Assets panel or the system's file manager) whose
// suffix is in setDropSuffixes() can be dropped; filesDropped() tells where.
class Viewport : public QRhiWidget
{
    Q_OBJECT

public:
    explicit Viewport(QWidget *parent = nullptr);
    ~Viewport() override;

    void resize(int x, int y);
    void update(std::function<void()> f);

    // Editor state the viewport shows and edits. Must be set before the first frame.
    void setEditorContext(Scene *scene, Selection *selection, QUndoStack *undoStack);

    // Exposure and tonemapping used to show the HDR scene. Redraws when they change.
    void setDisplaySettings(DisplaySettings *settings);

    void setGizmoMode(Gizmo::Mode mode);
    Gizmo::Mode gizmoMode() const { return m_gizmo.mode(); }
    // World or entity axes for move and rotate (scale always uses the entity's axes).
    void setGizmoSpace(Gizmo::Space space);
    Gizmo::Space gizmoSpace() const { return m_gizmo.space(); }

    // Frame statistics panel; while visible the viewport renders continuously.
    void setStatsVisible(bool visible);
    // GPU memory per fluid volume for its cache (Renderer::setFluidCacheBudget()).
    void setFluidCacheBudget(quint64 bytes);
    bool isStatsVisible() const;

    // Editor overlays: the grid's lines, the light icons, the gizmo and the selection
    // outline (on by default). Off, e.g. for screenshots: only the scene is drawn, and
    // the icons and the gizmo can't be clicked either (clicking still picks meshes).
    void setOverlaysVisible(bool visible);
    bool overlaysVisible() const { return m_overlays; }

    // Shading mode and background (the shading menu). viewSettingsChanged() when they change.
    void setViewSettings(const ViewSettings &settings);
    const ViewSettings &viewSettings() const { return m_view; }

    // For image renders: the backend and window the viewport draws with (valid once shown).
    QRhi::Implementation rhiBackend() const;

    // Where the camera is going: input moves this one, and the camera drawn on screen
    // follows it smoothly (see advanceCamera()). Jumps there in setCamera().
    const OrbitCamera &camera() const { return m_goal; }
    void setCamera(const OrbitCamera &camera);

    // Camera View: look through the scene camera (Scene::sceneCamera()), following it while
    // it moves. Orbiting, panning, zooming or flying leaves it, keeping the view where it is.
    // Turns itself off when the scene has no camera.
    void setCameraView(bool on);
    bool cameraView() const { return m_cameraView; }
    // Width / height of the rendered image, or 0 for the viewport's own (Render Settings).
    // In Camera View the parts of the viewport outside it are darkened; the camera icons
    // are drawn with it.
    void setRenderAspect(float aspect);

    void setCameraMode(CameraMode mode);
    CameraMode cameraMode() const { return m_cameraMode; }
    // Free camera speed, world units per second.
    void setFlySpeed(float speed);

    // Scene time in seconds (the Timeline's frame), passed to the renderer.
    void setTime(float seconds);
    float flySpeed() const { return m_flySpeed; }
    static constexpr float MinFlySpeed = 0.1f;
    static constexpr float MaxFlySpeed = 200.0f;

    // File suffixes (lower case, no dot) accepted by drag and drop.
    void setDropSuffixes(const QStringList &suffixes) { m_dropSuffixes = suffixes; }
    // Where something dropped at `pos` (widget pixels) goes in the world: on the ground
    // plane (y = 0) under the cursor, or in front of the camera when the ground isn't
    // under it. `onGround` tells which.
    QVector3D dropPoint(const QPointF &pos, bool *onGround = nullptr) const;

    // Node materials: why one can't be drawn (empty = fine). materialErrorsChanged() after a
    // frame that changed any.
    QString materialError(MaterialId id) const { return m_renderer.materialError(id); }
    // Why an emitter's particle graph can't be used (empty = fine); also reported through
    // materialErrorsChanged().
    QString particleGraphError(EntityId emitter) const { return m_renderer.particleGraphError(emitter); }
    // Why a material image couldn't be loaded (empty = fine or still loading).
    QString textureError(const QString &image) const { return m_renderer.textureError(image); }

    // Centers the scene in the part of the viewport not covered by the panels on the left
    // and right (a lens shift, smoothed like the camera). Off: centered in the whole widget.
    void setCenterInFreeArea(bool on);

signals:
    void materialErrorsChanged();
    void filesDropped(const QStringList &paths, const QPointF &pos);
    void cameraModeChanged(CameraMode mode);
    void flySpeedChanged(float speed);
    void viewSettingsChanged();
    void cameraViewChanged(bool on);
    // The frames the fluid volumes show without simulating changed (Renderer::fluidCachedFrames()).
    void fluidCacheChanged(const QList<QPair<int, int>> &frames);
    // Something the user should know that doesn't stop the viewport (the traced view's denoise
    // failing: OIDN missing or its error), each problem once.
    void warning(const QString &text);

protected:
    bool event(QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void initialize(QRhiCommandBuffer *cb) override;
    void render(QRhiCommandBuffer *cb) override;
    void releaseResources() override;

    void childEvent(QChildEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void leaveEvent(QEvent *event) override;

private:
    void updateGlassRects();
    // Lays the gizmo out on the selected entity; false if nothing (or nothing visible) is selected.
    bool layoutGizmo();
    void redraw();
    void stopFlying();
    void updateLensShift();
    QStringList droppableFiles(const QMimeData *mime) const;
    // Once per frame, before drawing: flies the goal by the held keys, then moves the
    // drawn camera towards the goal. Returns true while it's still moving.
    bool advanceCamera();
    // Leaves Camera View before the input moves the camera (no-op outside it).
    void leaveCameraView();
    // Camera View: where the rendered image is, in widget pixels (the whole widget when
    // the render has the viewport's aspect).
    QRectF cameraFrame() const;
    // Aspect of the camera icons' frustums: the render's.
    float iconAspect() const;
    // Curve editing: the selected entity if it's a curve, and its selected control point
    // (-1: none, or the point is gone); the gizmo's transform for that point (world position,
    // the entity's rotation).
    const Entity *selectedCurve() const;
    int curvePoint() const;
    Transform curvePointTransform(const Entity &e, int point) const;
    // Mouse press on the selected curve: a point picked, or one added (Ctrl: on the line, or
    // past the end). True if it handled the press.
    bool pressOnCurve(const QPointF &pos, bool ctrl);

    Renderer m_renderer;
    OrbitCamera m_camera; // drawn (also used by picking and the gizmo: what you see)
    OrbitCamera m_goal;   // where the input wants it
    Gizmo m_gizmo;
    StatsOverlay *m_stats = nullptr;
    DisplaySettings *m_display = nullptr;

    Scene *m_scene = nullptr;
    Selection *m_selection = nullptr;
    QUndoStack *m_undo = nullptr;

    EntityId m_curveEntity = InvalidEntity; // the curve m_curvePoint belongs to
    int m_curvePoint = -1;
    std::vector<QVector3D> m_curveDragBefore; // the points when the gizmo drag on one began

    Qt::MouseButton m_dragButton = Qt::NoButton; // camera drag
    QPoint m_lastMouse;

    QStringList m_dropSuffixes;
    bool m_centerInFreeArea = false;
    bool m_overlays = true;
    ViewSettings m_view;
    CameraMode m_cameraMode = CameraMode::Orbit;
    bool m_cameraView = false;
    float m_renderAspect = 0.0f;
    float m_editorFieldOfView = 50.0f; // the editor camera's lens, restored when leaving Camera View
    float m_flySpeed = 4.0f;
    float m_seconds = 0.0f;
    bool m_flying = false;   // free camera, right button held
    QPoint m_lookAnchor;     // global cursor position, kept there while looking
    QSet<int> m_flyKeys;     // movement keys held
    QElapsedTimer m_frameClock; // time between animated frames
    QList<QPair<int, int>> m_fluidCache; // last fluidCacheChanged()
    QString m_denoiseWarning;            // the last denoise error warning() reported
    bool m_animating = false;   // the previous frame asked for another one
};
