#include "mitsubaexport.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMatrix3x3>
#include <QTextStream>

#include <cmath>
#include <unordered_map>

#include "engine/io/hdrimage.h"
#include "engine/material/nodelibrary.h"
#include "engine/render/camera.h"
#include "engine/render/iblmaps.h"
#include "engine/scene/scene.h"
#include "engine/spectral/spectral.h"

namespace
{
float toLinear(float c)
{
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

QVector3D toLinear(const QVector3D &c)
{
    return { toLinear(c.x()), toLinear(c.y()), toLinear(c.z()) };
}

QVector3D toLinear(const QColor &c)
{
    return toLinear(QVector3D(float(c.redF()), float(c.greenF()), float(c.blueF())));
}

QString num(double v)
{
    return QString::number(v, 'g', 9);
}

QString vec(const QVector3D &v)
{
    return num(v.x()) + QLatin1String(", ") + num(v.y()) + QLatin1String(", ") + num(v.z());
}

QString escaped(const QString &s)
{
    return s.toHtmlEscaped();
}

// The surface of one material slot: the Material Output's unlinked values (colors linear).
struct Surface
{
    QVector3D baseColor;
    float roughness = 0.5f;
    float metallic = 0.0f;
    QVector3D emission;
    float alpha = 1.0f;
    float subsurface = 0.0f;
    float ior = 1.5f;
    float transmission = 0.0f;
    QVector3D attenuationColor { 1.0f, 1.0f, 1.0f };
    float attenuationDistance = 1.0f;
    float dispersion = 0.0f;
    AlphaMode mode = AlphaMode::Opaque;
    float cutoff = 0.5f;
    QStringList linked; // inputs fed by other nodes (their values aren't known here)
};

Surface surfaceOf(const Scene &scene, const Entity &e, int slot)
{
    Surface s;
    const Material *m = scene.material(e.material(slot));
    if (!m) {
        s.baseColor = toLinear(e.displayColor);
        s.roughness = e.roughness;
        s.metallic = e.metallic;
        return s;
    }
    s.mode = m->alphaMode;
    s.cutoff = m->alphaCutoff;
    const NodeType *type = NodeLibrary::instance().outputType();
    const GraphNode *out = nullptr;
    for (const GraphNode &n : m->graph.nodes)
        if (n.type == QLatin1String(NodeLibrary::OutputType)) {
            out = &n;
            break;
        }
    auto value = [&](const QString &name) -> QVariant {
        const PortDesc *port = type ? type->input(name) : nullptr;
        if (out && m->graph.linkTo(out->id, name))
            s.linked << name;
        if (out && out->values.contains(name))
            return out->values.value(name);
        return port ? port->defaultValue : QVariant();
    };
    auto f = [&](const QString &name, float fallback) {
        const QVariant v = value(name);
        bool ok = false;
        const float x = v.toFloat(&ok);
        return ok ? x : fallback;
    };
    auto color = [&](const QString &name, const QVector3D &fallback) {
        const QVariant v = value(name);
        return v.canConvert<QVector3D>() ? toLinear(v.value<QVector3D>()) : fallback;
    };
    s.baseColor = color(QStringLiteral("baseColor"), QVector3D(0.5f, 0.5f, 0.5f));
    s.roughness = f(QStringLiteral("roughness"), 0.5f);
    s.metallic = f(QStringLiteral("metallic"), 0.0f);
    s.emission = color(QStringLiteral("emission"), QVector3D());
    s.alpha = f(QStringLiteral("alpha"), 1.0f);
    s.subsurface = f(QStringLiteral("subsurface"), 0.0f);
    s.ior = f(QStringLiteral("ior"), 1.5f);
    s.transmission = f(QStringLiteral("transmission"), 0.0f);
    s.attenuationColor = color(QStringLiteral("attenuationColor"), QVector3D(1.0f, 1.0f, 1.0f));
    s.attenuationDistance = f(QStringLiteral("attenuationDistance"), 1.0f);
    s.dispersion = f(QStringLiteral("dispersion"), 0.0f);
    s.linked.removeDuplicates();
    return s;
}

// Lune clamps the roughness (mesh.frag) to keep highlights finite.
float lunesRoughness(float r)
{
    return std::max(r, 0.045f);
}

QString principled(const Surface &s, const QString &indent)
{
    return indent + QStringLiteral("<bsdf type=\"principled\">\n") + indent
        + QStringLiteral("    <rgb name=\"base_color\" value=\"%1\"/>\n").arg(vec(s.baseColor)) + indent
        + QStringLiteral("    <float name=\"roughness\" value=\"%1\"/>\n").arg(num(lunesRoughness(s.roughness))) + indent
        + QStringLiteral("    <float name=\"metallic\" value=\"%1\"/>\n").arg(num(s.metallic)) + indent
        + QStringLiteral("    <float name=\"specular\" value=\"0.5\"/>\n") + indent + QStringLiteral("</bsdf>\n");
}

// sigma_t(lambda) of attenuationColor over attenuationDistance, as mesh.frag computes it: the
// color's spectrum (Jakob-Hanika), -log of it per distance. Mitsuba's "lambda:value" list.
QString absorptionSpectrum(const Surface &s)
{
    std::array<double, 3> rgb;
    for (int k = 0; k < 3; ++k)
        rgb[size_t(k)] = std::clamp(double(s.attenuationColor[k]), 0.0, 1.0);
    const Spectral::Coefficients c = Spectral::optimizeCoefficients(rgb);
    const double distance = std::max(double(s.attenuationDistance), 1e-4);
    QStringList pairs;
    for (int lambda = Spectral::LambdaMin; lambda <= Spectral::LambdaMax; lambda += 5) {
        const double t = std::max(Spectral::evalSpectrum(c, lambda), 1e-4);
        pairs << QString::number(lambda) + QLatin1Char(':') + num(-std::log(t) / distance);
    }
    return pairs.join(QLatin1String(", "));
}

bool writePly(const QString &path, const Mesh &mesh, const Submesh &sm, const QMatrix4x4 &toWorld, QString *error)
{
    const QMatrix3x3 normalMatrix = toWorld.normalMatrix();
    const bool mirrored = toWorld.determinant() < 0.0f; // flips which side the faces show
    std::vector<qint32> remap(mesh.vertices.size(), -1);
    std::vector<quint32> used;
    std::vector<qint32> faces;
    faces.reserve(sm.indexCount);
    const quint32 end = std::min<quint32>(sm.firstIndex + sm.indexCount, quint32(mesh.indices.size()));
    for (quint32 i = sm.firstIndex; i + 3 <= end; i += 3) {
        quint32 tri[3] = { mesh.indices[i], mesh.indices[i + 1], mesh.indices[i + 2] };
        if (mirrored)
            std::swap(tri[1], tri[2]);
        for (quint32 v : tri) {
            if (remap[v] < 0) {
                remap[v] = qint32(used.size());
                used.push_back(v);
            }
            faces.push_back(remap[v]);
        }
    }

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        *error = QStringLiteral("Can't write %1").arg(QDir::toNativeSeparators(path));
        return false;
    }
    const QByteArray header = QStringLiteral("ply\nformat binary_little_endian 1.0\nelement vertex %1\n"
                                             "property float x\nproperty float y\nproperty float z\n"
                                             "property float nx\nproperty float ny\nproperty float nz\n"
                                             "property float u\nproperty float v\nelement face %2\n"
                                             "property list uchar int vertex_indices\nend_header\n")
                                  .arg(used.size())
                                  .arg(faces.size() / 3)
                                  .toLatin1();
    file.write(header);
    QByteArray data;
    data.reserve(qsizetype(used.size() * 32 + faces.size() / 3 * 13));
    auto putFloat = [&](float x) { data.append(reinterpret_cast<const char *>(&x), 4); };
    for (quint32 v : used) {
        const MeshVertex &mv = mesh.vertices[v];
        const QVector3D p = toWorld.map(mv.position);
        const float *nm = normalMatrix.constData(); // column-major
        const QVector3D n0 = mv.normal;
        QVector3D n(nm[0] * n0.x() + nm[3] * n0.y() + nm[6] * n0.z(), nm[1] * n0.x() + nm[4] * n0.y() + nm[7] * n0.z(),
                    nm[2] * n0.x() + nm[5] * n0.y() + nm[8] * n0.z());
        n.normalize();
        putFloat(p.x()); putFloat(p.y()); putFloat(p.z());
        putFloat(n.x()); putFloat(n.y()); putFloat(n.z());
        putFloat(mv.uv.x()); putFloat(1.0f - mv.uv.y()); // glTF's top-left origin -> bottom-left
    }
    for (size_t i = 0; i < faces.size(); i += 3) {
        data.append(char(3));
        data.append(reinterpret_cast<const char *>(&faces[i]), 12);
    }
    if (file.write(data) != data.size()) {
        *error = QStringLiteral("Can't write %1").arg(QDir::toNativeSeparators(path));
        return false;
    }
    return true;
}
} // namespace

namespace MitsubaExport
{
void cauchy(float ior, float dispersion, double *a, double *b)
{
    // Abbe number V = (n_d - 1) / (n_F - n_C) at 587.6, 486.1 and 656.3 nm; dispersion = 20 / V.
    const double invDiff = 1.0 / (1.0 / (0.4861 * 0.4861) - 1.0 / (0.6563 * 0.6563));
    *b = (double(ior) - 1.0) * double(dispersion) / 20.0 * invDiff;
    *a = double(ior) - *b / (0.5876 * 0.5876);
}

bool write(const Scene &scene, const OrbitCamera &camera, const QSize &size, bool skybox, const QString &folder,
           QStringList *warnings, QString *error)
{
    QString localError;
    if (!error)
        error = &localError;
    QStringList localWarnings;
    if (!warnings)
        warnings = &localWarnings;
    const QDir dir(folder);
    if (!QDir().mkpath(dir.filePath(QStringLiteral("meshes")))) {
        *error = QStringLiteral("Can't create %1").arg(QDir::toNativeSeparators(folder));
        return false;
    }

    QString defaults; // the dispersive materials' ior parameters
    QJsonArray dispersive;
    bool media = false;

    // --- Shapes: one per entity and material slot ---
    QString shapes;
    int shapeCount = 0;
    QStringList warnedMaterials;
    for (const Entity &e : scene.entities()) {
        if (e.emitter || e.fluid)
            *warnings << QStringLiteral("%1: particles and fluids aren't exported.").arg(e.name);
        if (!e.mesh || e.mesh->indices.empty() || !e.visible)
            continue;
        const QMatrix4x4 toWorld = e.transform.matrix();
        for (int slot = 0; slot < int(e.mesh->submeshes.size()); ++slot) {
            const Submesh &sm = e.mesh->submeshes[size_t(slot)];
            if (sm.indexCount == 0)
                continue;
            const Surface s = surfaceOf(scene, e, slot);
            const Material *material = scene.material(e.material(slot));
            if (material && !warnedMaterials.contains(material->name)) {
                if (!s.linked.isEmpty())
                    *warnings << QStringLiteral("Material %1: linked inputs (%2) use their unlinked values.")
                                     .arg(material->name, s.linked.join(QLatin1String(", ")));
                if (s.subsurface > 0.0f)
                    *warnings << QStringLiteral("Material %1: subsurface scattering isn't exported.").arg(material->name);
                warnedMaterials << material->name;
            }
            if (s.mode == AlphaMode::Clip && s.alpha < s.cutoff)
                continue; // cut away entirely

            const QString file = QStringLiteral("meshes/%1.ply").arg(shapeCount, 3, 10, QLatin1Char('0'));
            if (!writePly(dir.filePath(file), *e.mesh, sm, toWorld, error))
                return false;

            QString bsdf;
            const QString in = QStringLiteral("        ");
            const bool glass = s.mode == AlphaMode::Blend && s.transmission > 0.0f;
            if (glass) {
                QString ior = num(s.ior);
                if (s.dispersion > 0.0f) {
                    const QString name = QStringLiteral("ior_%1").arg(shapeCount);
                    double a = 0.0, b = 0.0;
                    cauchy(s.ior, s.dispersion, &a, &b);
                    dispersive.append(QJsonObject { { QStringLiteral("parameter"), name },
                                                    { QStringLiteral("ior"), double(s.ior) },
                                                    { QStringLiteral("dispersion"), double(s.dispersion) },
                                                    { QStringLiteral("a"), a },
                                                    { QStringLiteral("b"), b } });
                    defaults += QStringLiteral("    <default name=\"%1\" value=\"%2\"/>\n").arg(name, num(s.ior));
                    ior = QLatin1Char('$') + name;
                }
                const float r = lunesRoughness(s.roughness);
                QString dielectric;
                if (r <= 0.05f) {
                    dielectric = in + QStringLiteral("<bsdf type=\"dielectric\">\n") + in
                        + QStringLiteral("    <float name=\"int_ior\" value=\"%1\"/>\n").arg(ior) + in
                        + QStringLiteral("    <float name=\"ext_ior\" value=\"1.0\"/>\n") + in + QStringLiteral("</bsdf>\n");
                } else {
                    dielectric = in + QStringLiteral("<bsdf type=\"roughdielectric\">\n") + in
                        + QStringLiteral("    <string name=\"distribution\" value=\"ggx\"/>\n") + in
                        + QStringLiteral("    <float name=\"alpha\" value=\"%1\"/>\n").arg(num(r * r)) + in
                        + QStringLiteral("    <float name=\"int_ior\" value=\"%1\"/>\n").arg(ior) + in
                        + QStringLiteral("    <float name=\"ext_ior\" value=\"1.0\"/>\n") + in + QStringLiteral("</bsdf>\n");
                }
                if (s.transmission >= 1.0f) {
                    bsdf = dielectric;
                } else {
                    bsdf = in + QStringLiteral("<bsdf type=\"blendbsdf\">\n") + in
                        + QStringLiteral("    <float name=\"weight\" value=\"%1\"/>\n").arg(num(s.transmission))
                        + principled(s, in + QStringLiteral("    ")) + dielectric.replace(in, in + QStringLiteral("    "))
                        + in + QStringLiteral("</bsdf>\n");
                }
                const QVector3D a = s.attenuationColor;
                if (a.x() < 1.0f || a.y() < 1.0f || a.z() < 1.0f) {
                    media = true;
                    bsdf += in + QStringLiteral("<medium type=\"homogeneous\" name=\"interior\">\n") + in
                        + QStringLiteral("    <spectrum name=\"sigma_t\" value=\"%1\"/>\n").arg(absorptionSpectrum(s)) + in
                        + QStringLiteral("    <float name=\"albedo\" value=\"0\"/>\n") + in + QStringLiteral("</medium>\n");
                }
            } else if (s.mode == AlphaMode::Blend && s.alpha < 1.0f) {
                bsdf = in + QStringLiteral("<bsdf type=\"mask\">\n") + in
                    + QStringLiteral("    <float name=\"opacity\" value=\"%1\"/>\n").arg(num(s.alpha))
                    + principled(s, in + QStringLiteral("    ")) + in + QStringLiteral("</bsdf>\n");
            } else {
                bsdf = principled(s, in);
            }
            if (s.emission.x() > 0.0f || s.emission.y() > 0.0f || s.emission.z() > 0.0f)
                bsdf += in + QStringLiteral("<emitter type=\"area\">\n") + in
                    + QStringLiteral("    <rgb name=\"radiance\" value=\"%1\"/>\n").arg(vec(s.emission)) + in
                    + QStringLiteral("</emitter>\n");

            shapes += QStringLiteral("    <!-- %1, slot %2 -->\n").arg(escaped(e.name)).arg(slot);
            shapes += QStringLiteral("    <shape type=\"ply\">\n        <string name=\"filename\" value=\"%1\"/>\n").arg(file);
            shapes += bsdf;
            shapes += QStringLiteral("    </shape>\n");
            ++shapeCount;
        }
    }

    // --- Environment: the first enabled one, or the default gradient (as the renderer) ---
    Environment environment;
    QMatrix4x4 envRotation;
    bool hasEnvironment = false;
    for (const Entity &e : scene.entities())
        if (e.environment && e.environment->enabled) {
            environment = *e.environment;
            Transform rotationOnly;
            rotationOnly.rotation = e.transform.rotation;
            envRotation = rotationOnly.matrix();
            hasEnvironment = true;
            break;
        }
    HdrImage envImage;
    if (!environment.image.isEmpty()) {
        QString loadError;
        envImage = HdrIO::load(environment.image, &loadError);
        if (envImage.isNull())
            *warnings << QStringLiteral("The environment image couldn't be read (%1): the gradient is used.").arg(loadError);
    }
    if (envImage.isNull())
        envImage = IblMaps::gradient(environment.skyColor, environment.groundColor);
    if (!HdrIO::save(envImage, dir.filePath(QStringLiteral("environment.hdr")), error))
        return false;
    const bool background = hasEnvironment && environment.background && skybox;
    // Lune: u = atan2(d.z, d.x) / 2pi + 0.5 of the environment direction d = R^T w. Mitsuba:
    // u = atan2(v.x, -v.z) / 2pi of v = to_world^-1 w. v = (-d.z, d.y, d.x) = P d matches, so
    // to_world = R P^T. (v from the top, acos(y) / pi, is the same in both.)
    QMatrix4x4 p;
    p.setRow(0, QVector4D(0, 0, -1, 0));
    p.setRow(1, QVector4D(0, 1, 0, 0));
    p.setRow(2, QVector4D(1, 0, 0, 0));
    const QMatrix4x4 envToWorld = envRotation * p.transposed();
    QStringList envMatrix;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            envMatrix << num(envToWorld(r, c));

    // --- Lights (and the default sun of a scene without any) ---
    QString lights;
    int lightCount = 0;
    for (const Entity &e : scene.entities()) {
        if (!e.light || !e.light->enabled)
            continue;
        const QVector3D power = toLinear(e.light->color) * e.light->intensity;
        if (e.light->type == Light::Point && e.light->size > 0.0f) {
            // A sphere of the light's size (its soft shadows' radius): a point can't be reached
            // through glass by a path tracer (no caustics, a black shadow). A sphere of radius r
            // and radiance L has the intensity L pi r^2 in every direction.
            const float r = e.light->size;
            lights += QStringLiteral("    <shape type=\"sphere\">\n        <point name=\"center\" x=\"%1\" y=\"%2\" z=\"%3\"/>\n"
                                     "        <float name=\"radius\" value=\"%4\"/>\n"
                                     "        <emitter type=\"area\">\n            <rgb name=\"radiance\" value=\"%5\"/>\n"
                                     "        </emitter>\n    </shape>\n")
                          .arg(num(e.transform.position.x()), num(e.transform.position.y()),
                               num(e.transform.position.z()), num(r), vec(power / float(3.14159265358979 * r * r)));
        } else if (e.light->type == Light::Point) {
            lights += QStringLiteral("    <emitter type=\"point\">\n        <point name=\"position\" x=\"%1\" y=\"%2\" z=\"%3\"/>\n"
                                     "        <rgb name=\"intensity\" value=\"%4\"/>\n    </emitter>\n")
                          .arg(num(e.transform.position.x()), num(e.transform.position.y()),
                               num(e.transform.position.z()), vec(power));
        } else {
            lights += QStringLiteral("    <emitter type=\"directional\">\n        <vector name=\"direction\" value=\"%1\"/>\n"
                                     "        <rgb name=\"irradiance\" value=\"%2\"/>\n    </emitter>\n")
                          .arg(vec(Light::direction(e.transform)), vec(power));
        }
        ++lightCount;
    }
    if (lightCount == 0)
        lights += QStringLiteral("    <!-- Lune's default sun (the scene has no light) -->\n"
                                 "    <emitter type=\"directional\">\n        <vector name=\"direction\" value=\"%1\"/>\n"
                                 "        <rgb name=\"irradiance\" value=\"3, 3, 3\"/>\n    </emitter>\n")
                      .arg(vec(QVector3D(-0.45f, -0.8f, -0.35f).normalized()));

    // --- The file ---
    QString all;
    QTextStream o(&all);
    o << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
    o << "<!-- Exported by Lune (MitsubaExport). Spectral variants: the sensor's response is the\n"
         "     band $wmin..$wmax nm, which tools/compare_mitsuba.py narrows per band for dispersion. -->\n";
    o << "<scene version=\"3.0.0\">\n";
    o << "    <default name=\"spp\" value=\"256\"/>\n";
    o << "    <default name=\"max_depth\" value=\"32\"/>\n";
    o << "    <default name=\"wmin\" value=\"" << Spectral::LambdaMin << "\"/>\n";
    o << "    <default name=\"wmax\" value=\"" << Spectral::LambdaMax << "\"/>\n";
    o << defaults;
    o << "\n    <integrator type=\"" << (media ? "volpath" : "path") << "\">\n";
    o << "        <integer name=\"max_depth\" value=\"$max_depth\"/>\n";
    o << "        <boolean name=\"hide_emitters\" value=\"" << (background ? "false" : "true") << "\"/>\n";
    o << "    </integrator>\n\n";
    o << "    <sensor type=\"perspective\">\n";
    o << "        <string name=\"fov_axis\" value=\"y\"/>\n";
    o << "        <float name=\"fov\" value=\"" << num(camera.fieldOfView) << "\"/>\n";
    o << "        <float name=\"near_clip\" value=\"" << num(camera.nearPlane) << "\"/>\n";
    o << "        <float name=\"far_clip\" value=\"" << num(camera.farPlane) << "\"/>\n";
    o << "        <transform name=\"to_world\">\n";
    const QVector3D eye = camera.eye();
    o << "            <lookat origin=\"" << vec(eye) << "\" target=\"" << vec(eye + camera.forward()) << "\" up=\""
      << vec(camera.up()) << "\"/>\n";
    o << "        </transform>\n";
    o << "        <sampler type=\"independent\">\n            <integer name=\"sample_count\" value=\"$spp\"/>\n        </sampler>\n";
    o << "        <film type=\"hdrfilm\">\n";
    o << "            <integer name=\"width\" value=\"" << size.width() << "\"/>\n";
    o << "            <integer name=\"height\" value=\"" << size.height() << "\"/>\n";
    o << "            <string name=\"pixel_format\" value=\"rgba\"/>\n";
    o << "            <rfilter type=\"box\"/>\n";
    o << "        </film>\n";
    o << "        <spectrum type=\"regular\" name=\"srf\">\n";
    o << "            <float name=\"wavelength_min\" value=\"$wmin\"/>\n";
    o << "            <float name=\"wavelength_max\" value=\"$wmax\"/>\n";
    o << "            <string name=\"values\" value=\"1, 1\"/>\n";
    o << "        </spectrum>\n";
    o << "    </sensor>\n\n";
    // The markers let tools/compare_mitsuba.py render the environment and the lights apart.
    o << "    <!-- lune:environment begin -->\n";
    o << "    <emitter type=\"envmap\">\n";
    o << "        <string name=\"filename\" value=\"environment.hdr\"/>\n";
    o << "        <float name=\"scale\" value=\"" << num(environment.intensity) << "\"/>\n";
    o << "        <transform name=\"to_world\">\n            <matrix value=\"" << envMatrix.join(QLatin1Char(' ')) << "\"/>\n        </transform>\n";
    o << "    </emitter>\n";
    o << "    <!-- lune:environment end -->\n\n";
    o << "    <!-- lune:lights begin -->\n" << lights << "    <!-- lune:lights end -->\n\n" << shapes;
    o << "</scene>\n";
    o.flush();

    QFile file(dir.filePath(QStringLiteral("scene.xml")));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text) || file.write(all.toUtf8()) < 0) {
        *error = QStringLiteral("Can't write %1").arg(QDir::toNativeSeparators(file.fileName()));
        return false;
    }
    file.close();

    const QJsonObject info {
        { QStringLiteral("version"), 1 },
        { QStringLiteral("width"), size.width() },
        { QStringLiteral("height"), size.height() },
        { QStringLiteral("background"), background },
        { QStringLiteral("media"), media },
        { QStringLiteral("dispersive"), dispersive },
        { QStringLiteral("warnings"), QJsonArray::fromStringList(*warnings) },
    };
    QFile infoFile(dir.filePath(QStringLiteral("lune_mitsuba.json")));
    if (!infoFile.open(QIODevice::WriteOnly) || infoFile.write(QJsonDocument(info).toJson()) < 0) {
        *error = QStringLiteral("Can't write %1").arg(QDir::toNativeSeparators(infoFile.fileName()));
        return false;
    }
    return true;
}
} // namespace MitsubaExport
