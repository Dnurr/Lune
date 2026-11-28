#pragma once

#include <QElapsedTimer>
#include <QUndoCommand>
#include <QVariant>

#include "engine/scene/entity.h"
#include "engine/scene/material.h"
#include "engine/scene/timeline.h"

class Scene;
class Selection;

// Every change to the scene made by the user goes through one of these commands,
// pushed on the editor's QUndoStack: that's what makes it undoable.
// (Code that must not be undoable, e.g. loading a file, edits the Scene directly.)

class AddEntityCommand : public QUndoCommand
{
public:
    // `prototype`: name, transform, mesh of the new entity (its id is assigned on the first redo).
    AddEntityCommand(Scene *scene, Selection *selection, const Entity &prototype);

    void redo() override;
    void undo() override;

    EntityId entityId() const { return m_entity.id; }

private:
    Scene *m_scene;
    Selection *m_selection;
    Entity m_entity; // id assigned on the first redo, then reused
    EntityId m_previousSelection = InvalidEntity;
};

class DeleteEntityCommand : public QUndoCommand
{
public:
    DeleteEntityCommand(Scene *scene, Selection *selection, EntityId id);

    void redo() override;
    void undo() override;

private:
    Scene *m_scene;
    Selection *m_selection;
    Entity m_entity; // full copy, to restore it on undo
    int m_index = -1;
    bool m_wasSelected = false;
};

class RenameEntityCommand : public QUndoCommand
{
public:
    RenameEntityCommand(Scene *scene, EntityId id, const QString &newName);

    void redo() override;
    void undo() override;

private:
    Scene *m_scene;
    EntityId m_id;
    QString m_before, m_after;
};

// Adds or removes an optional component (engine/scene/components.h), e.g. Post Process on
// a camera. Removing keeps the values, so undo brings them back as they were.
class SetComponentCommand : public QUndoCommand
{
public:
    SetComponentCommand(Scene *scene, EntityId id, int component, bool present);

    void redo() override;
    void undo() override;

private:
    Scene *m_scene;
    EntityId m_entity;
    Entity m_before; // the whole entity: components are small
    int m_component;
    bool m_present;
};

// Edit of any reflected property (see engine/scene/components.h), used by the Inspector.
// Consecutive edits of the same property of the same entity that arrive close together
// (e.g. the many small steps of a drag on a label) merge into one undo step.
// An animated property gets a key at the scene's frame with the new value (added, or the
// key there changed): its keys decide its value (engine/scene/animation.h).
class SetPropertyCommand : public QUndoCommand
{
public:
    SetPropertyCommand(Scene *scene, EntityId id, int component, int property, const QVariant &after);

    void redo() override;
    void undo() override;

    int id() const override { return 2; }
    bool mergeWith(const QUndoCommand *other) override;

private:
    void apply(const QVariant &value, const std::vector<AnimationTrack> &animation);

    Scene *m_scene;
    EntityId m_entity;
    int m_component, m_property;
    QVariant m_before, m_after;
    bool m_keyed = false; // animated: m_animAfter has the key
    double m_frame = 0.0;
    std::vector<AnimationTrack> m_animBefore, m_animAfter;
    QElapsedTimer m_lastEdit;
};

// Transform edit.
// From the Inspector: consecutive edits of the same field of the same entity that arrive
// close together (e.g. the many small steps of a drag on a label) merge into one undo step.
// From a gizmo drag: the scene is previewed live during the drag, then one command with the
// explicit `before` state is pushed on release (never merged).
// Animated position / rotation / scale get a key at the scene's frame, like SetPropertyCommand.
class SetTransformCommand : public QUndoCommand
{
public:
    SetTransformCommand(Scene *scene, EntityId id, const Transform &after, TransformField field);
    SetTransformCommand(Scene *scene, EntityId id, const Transform &before, const Transform &after, TransformField field);

    void redo() override;
    void undo() override;

    int id() const override { return 1; }
    bool mergeWith(const QUndoCommand *other) override;

private:
    Scene *m_scene;
    EntityId m_entity;
    Transform m_before, m_after;
    void keyAnimated(); // m_animAfter: keys for the animated transform properties
    void apply(const Transform &transform, const std::vector<AnimationTrack> &animation);

    TransformField m_field;
    bool m_mergeable = true;
    bool m_keyed = false;
    double m_frame = 0.0;
    std::vector<AnimationTrack> m_animBefore, m_animAfter;
    QElapsedTimer m_lastEdit;
};

// Replaces an entity's keyframes (engine/scene/animation.h builds the new set: a key added
// or removed, an interpolation changed, a track cleared), then evaluates them at the scene's
// frame.
class SetAnimationCommand : public QUndoCommand
{
public:
    SetAnimationCommand(Scene *scene, EntityId id, std::vector<AnimationTrack> after, const QString &text);
    // After a drag previewed on the scene (curve editor): `before` is the entity as it was.
    SetAnimationCommand(Scene *scene, EntityId id, const Entity &before, std::vector<AnimationTrack> after,
                        const QString &text);

    void redo() override;
    void undo() override;

private:
    Scene *m_scene;
    EntityId m_entity;
    std::vector<AnimationTrack> m_before, m_after;
    Entity m_entityBefore; // the values before, for undo (removing a track keeps them evaluated)
};

// ---------------------------------------------------------------------------
// Materials
// ---------------------------------------------------------------------------

// New material in the scene's library, optionally assigned to an entity in the same step.
class AddMaterialCommand : public QUndoCommand
{
public:
    // Adds the material and, if `assignTo` is an entity, puts it in that entity's `slot`.
    AddMaterialCommand(Scene *scene, const Material &prototype, EntityId assignTo = InvalidEntity, int slot = 0);

    void redo() override;
    void undo() override;

    MaterialId materialId() const { return m_material.id; }

private:
    Scene *m_scene;
    Material m_material; // id assigned on the first redo, then reused
    EntityId m_entity;
    int m_slot = 0;
    MaterialId m_previous = NoMaterial; // the entity's material before
};

// Puts a material (or none) in one of an entity's material slots.
class AssignMaterialCommand : public QUndoCommand
{
public:
    AssignMaterialCommand(Scene *scene, EntityId entity, int slot, MaterialId material);

    void redo() override;
    void undo() override;

private:
    Scene *m_scene;
    EntityId m_entity;
    int m_slot;
    MaterialId m_before, m_after;
};

// Any edit of a material's node graph: the whole graph before and after (graphs are small).
// Edits with the same non-empty `mergeKey` on the same material that arrive close together
// (dragging a node, scrubbing a value) merge into one undo step.
class SetMaterialGraphCommand : public QUndoCommand
{
public:
    SetMaterialGraphCommand(Scene *scene, MaterialId material, const NodeGraph &after, const QString &text,
                            const QString &mergeKey = QString());

    void redo() override;
    void undo() override;

    int id() const override { return 4; }
    bool mergeWith(const QUndoCommand *other) override;

private:
    Scene *m_scene;
    MaterialId m_material;
    NodeGraph m_before, m_after;
    QString m_mergeKey;
    QElapsedTimer m_lastEdit;
};

// The particle graph of an emitter entity (ParticleEmitter::graph). Edits with the same merge
// key close together (dragging a value) merge into one undo step.
class SetEmitterGraphCommand : public QUndoCommand
{
public:
    SetEmitterGraphCommand(Scene *scene, EntityId entity, const NodeGraph &after, const QString &text,
                           const QString &mergeKey = QString());

    void redo() override;
    void undo() override;

    int id() const override { return 7; }
    bool mergeWith(const QUndoCommand *other) override;

private:
    void apply(const NodeGraph &graph);

    Scene *m_scene;
    EntityId m_entity;
    NodeGraph m_before, m_after;
    QString m_mergeKey;
    QElapsedTimer m_lastEdit;
};

// The control points of a curve entity (Curve::points): a point moved, added or removed.
// Edits with the same merge key close together merge into one undo step.
class SetCurvePointsCommand : public QUndoCommand
{
public:
    SetCurvePointsCommand(Scene *scene, EntityId entity, std::vector<QVector3D> before, std::vector<QVector3D> after,
                          const QString &text, const QString &mergeKey = QString());

    void redo() override;
    void undo() override;

    int id() const override { return 8; }
    bool mergeWith(const QUndoCommand *other) override;

private:
    void apply(const std::vector<QVector3D> &points);

    Scene *m_scene;
    EntityId m_entity;
    std::vector<QVector3D> m_before, m_after;
    QString m_mergeKey;
    QElapsedTimer m_lastEdit;
};

// A material's alpha mode and cutoff. Cutoff edits close together (dragging the value)
// merge into one undo step.
class SetMaterialAlphaCommand : public QUndoCommand
{
public:
    SetMaterialAlphaCommand(Scene *scene, MaterialId material, AlphaMode mode, float cutoff);

    void redo() override;
    void undo() override;

    int id() const override { return 5; }
    bool mergeWith(const QUndoCommand *other) override;

private:
    Scene *m_scene;
    MaterialId m_material;
    AlphaMode m_beforeMode = AlphaMode::Opaque, m_afterMode;
    float m_beforeCutoff = 0.5f, m_afterCutoff;
    QElapsedTimer m_lastEdit;
};

// Frame range / frame rate. Consecutive edits within a short time merge (scrubbing a field).
class SetTimelineCommand : public QUndoCommand
{
public:
    SetTimelineCommand(Scene *scene, const Timeline &timeline);

    void redo() override;
    void undo() override;
    int id() const override { return 6; }
    bool mergeWith(const QUndoCommand *other) override;

private:
    Scene *m_scene;
    Timeline m_before, m_after;
    qint64 m_time; // ms since epoch, for merging
};

class RenameMaterialCommand : public QUndoCommand
{
public:
    RenameMaterialCommand(Scene *scene, MaterialId material, const QString &name);

    void redo() override;
    void undo() override;

private:
    Scene *m_scene;
    MaterialId m_material;
    QString m_before, m_after;
};
