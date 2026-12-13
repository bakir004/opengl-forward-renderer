#include "XpbdSoftBodyScene.h"

#include "core/Primitives.h"

#include <imgui.h>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <utility>

namespace
{
    constexpr glm::vec3 kBallColor{0.95f, 0.95f, 0.98f}; // same as the Bullet scene
    constexpr glm::vec3 kBoxColor{1.0f, 0.35f, 0.18f};

    std::unique_ptr<MeshBuffer> CreateDynamicMesh(const std::vector<VertexPC>& vertices,
                                                  const std::vector<unsigned int>& indices)
    {
        return std::make_unique<MeshBuffer>(
            vertices.data(),
            static_cast<GLsizeiptr>(vertices.size() * sizeof(VertexPC)),
            static_cast<GLsizei>(vertices.size()),
            indices.data(),
            static_cast<GLsizei>(indices.size()),
            PrimitiveMeshData::CreateLayout(),
            GL_DYNAMIC_DRAW);
    }

    std::unique_ptr<MeshBuffer> CreateDynamicSurfaceMesh(
        const std::vector<XpbdSurfaceVertex>& vertices,
        const std::vector<unsigned int>& indices)
    {
        const VertexLayout layout({
            {0, 3, GL_FLOAT, GL_FALSE},
            {1, 3, GL_FLOAT, GL_FALSE},
            {2, 3, GL_FLOAT, GL_FALSE},
        });
        return std::make_unique<MeshBuffer>(
            vertices.data(),
            static_cast<GLsizeiptr>(vertices.size() * sizeof(XpbdSurfaceVertex)),
            static_cast<GLsizei>(vertices.size()),
            indices.data(),
            static_cast<GLsizei>(indices.size()),
            layout,
            GL_DYNAMIC_DRAW);
    }

    glm::vec3 ToGlm(const SoftVec3& v) { return {v.x, v.y, v.z}; }

    /// Fills the unindexed ball vertices (3 per triangle) with flat face normals
    /// (like the Bullet scene's dFdx/dFdy shading) or smooth node normals.
    void UpdateSurfaceVertices(const std::vector<SoftVec3>& positions,
                               const std::vector<unsigned int>& indices,
                               bool flat,
                               std::vector<glm::vec3>& node_normals,
                               std::vector<XpbdSurfaceVertex>& vertices)
    {
        if (!flat)
        {
            node_normals.assign(positions.size(), glm::vec3(0.0f));
            for (size_t i = 0; i + 2 < indices.size(); i += 3)
            {
                const glm::vec3 a = ToGlm(positions[indices[i]]);
                const glm::vec3 n = glm::cross(ToGlm(positions[indices[i + 1]]) - a,
                                               ToGlm(positions[indices[i + 2]]) - a);
                for (int k = 0; k < 3; ++k)
                    node_normals[indices[i + k]] += n;
            }
            for (auto& n : node_normals)
            {
                const float length = glm::length(n);
                n = length > 1e-8f ? n / length : glm::vec3(0.0f, 1.0f, 0.0f);
            }
        }

        for (size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            const glm::vec3 a = ToGlm(positions[indices[i]]);
            const glm::vec3 b = ToGlm(positions[indices[i + 1]]);
            const glm::vec3 c = ToGlm(positions[indices[i + 2]]);
            glm::vec3 face = glm::cross(b - a, c - a);
            const float length = glm::length(face);
            face = length > 1e-12f ? face / length : glm::vec3(0.0f, 1.0f, 0.0f);
            const glm::vec3 corners[3] = {a, b, c};
            for (int k = 0; k < 3; ++k)
            {
                auto& v = vertices[i + k];
                v.position = corners[k];
                v.normal = flat ? face : node_normals[indices[i + k]];
                v.color = kBallColor;
            }
        }
    }

    void HelpTooltip(const char* text)
    {
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", text);
    }

    /// Logarithmic compliance slider (Ctrl+click for exact input) with a tooltip
    /// showing the value where the constraint starts to become noticeably soft.
    bool ComplianceSlider(const char* label, float* value, float min, float max,
                          float soft_reference, const char* what)
    {
        const bool changed = ImGui::SliderFloat(
            label, value, min, max, "%.2e",
            ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(
                "%s\nHigher compliance = softer (compliance = 1 / stiffness).\n"
                "Becomes noticeably soft above ~dt^2 * w = %.2e\n"
                "(substep dt, w = summed inverse mass of the constraint).\n"
                "Ctrl+click to type an exact value.",
                what, soft_reference);
        }
        return changed;
    }

    /// Logarithmic constraint-damping slider (0 = off) with the resulting
    /// Macklin gamma for the given compliance shown in the tooltip.
    bool ConstraintDampingSlider(const char* label, float* beta, float compliance, float h)
    {
        const bool changed = ImGui::SliderFloat(
            label, beta, 0.0f, 10.0f, "%.2e",
            ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(
                "XPBD constraint damping beta (Macklin et al. 2016), 0 = off.\n"
                "Damps only motion along each link / the volume gradient, so free\n"
                "fall and rigid motion are not slowed down.\n"
                "gamma = compliance * beta / dt; for the edge links now: %.3f\n"
                "(stiffer links need a larger beta for the same damping).",
                compliance * *beta / std::max(h, 1e-6f));
        }
        return changed;
    }

    bool ShapeDampingSlider(const char* label, float* k)
    {
        const bool changed = ImGui::SliderFloat(label, k, 0.0f, 1.0f, "%.3f",
                                                ImGuiSliderFlags_Logarithmic |
                                                    ImGuiSliderFlags_AlwaysClamp);
        HelpTooltip("Rigid-mode velocity damping (Mueller 2007, sec. 3.5), 0 = off.\n"
                    "Per substep, each node's velocity moves this fraction towards the\n"
                    "body's rigid motion (linear + angular). Depends on the substep count.");
        return changed;
    }
}

XpbdSoftBodyScene::~XpbdSoftBodyScene()
{
    if (m_world != nullptr)
        m_api.softWorldDestroy(m_world);
}

void XpbdSoftBodyScene::OnActivated()
{
    // Scripted runs: XPBD_METRICS_CSV=<path> records metrics on activation.
    if (const char* env_path = std::getenv("XPBD_METRICS_CSV");
        env_path != nullptr && env_path[0] != '\0')
    {
        m_metricsPath = env_path;
        m_recordMetrics = true;
        m_metricsStatus = "Recording...";
    }
    // Optional box CSV path for scripted runs (default xpbd_box_metrics.csv).
    if (const char* env_path = std::getenv("XPBD_BOX_METRICS_CSV");
        env_path != nullptr && env_path[0] != '\0')
    {
        m_boxMetricsPath = env_path;
    }
    ResetSimulation();
}

void XpbdSoftBodyScene::OnImGuiRender()
{
    ImGui::Begin("Physics", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::TextUnformatted("Backend: XPBD");
    ImGui::Separator();
    ImGui::Text("Frame: %.1f FPS", ImGui::GetIO().Framerate);
    ImGui::Text("XPBD step (1 frame, %d substeps): %.3f ms",
                m_ballParams.substeps, m_physicsStats.total_ms);
    ImGui::Text("  Predict: %.3f ms", m_physicsStats.prediction_ms);
    ImGui::Text("  Constraints + contacts: %.3f ms", m_physicsStats.constraints_ms);
    ImGui::Text("  Collision detection: %.3f ms", m_physicsStats.collision_ms);
    ImGui::Text("  Velocity/update: %.3f ms", m_physicsStats.update_ms);
    ImGui::Text("Nodes: %zu", m_physicsStats.node_count);
    ImGui::Text("Faces: %zu", m_physicsStats.face_count);
    ImGui::Text("Sim time: %.2f s  dropped frame steps: %d", m_simTime, m_droppedFrames);

    if (ImGui::CollapsingHeader("Ball", ImGuiTreeNodeFlags_DefaultOpen))
    {
        const size_t vertex_count = m_ball != nullptr ? m_api.softBodyGetNodeCount(m_ball) : 0;
        const size_t triangle_count = m_ball != nullptr ? m_api.softBodyGetFaceCount(m_ball) : 0;
        ImGui::Text("Vertices: %zu  Triangles: %zu", vertex_count, triangle_count);
        if (m_ball != nullptr)
            ImGui::Text("Edge links: %zu  Bending links: %zu",
                        m_api.softBodyGetEdgeConstraintCount(m_ball),
                        m_api.softBodyGetBendingConstraintCount(m_ball));

        // Reference compliance where a constraint becomes noticeably soft.
        const float h = m_ballParams.frame_timestep / std::max(1, m_ballParams.substeps);
        const float mean_w = m_ball != nullptr ? m_api.softBodyGetMeanInverseMass(m_ball) : 0.0f;
        const float link_reference = h * h * 2.0f * mean_w;
        const float area = 4.0f * 3.14159265f * xpbd_scene::kBallRadius * xpbd_scene::kBallRadius;
        const float volume_reference =
            vertex_count > 0 ? h * h * mean_w * area * area / static_cast<float>(vertex_count) : 0.0f;

        bool changed = false;
        if (ImGui::TreeNodeEx("Solver", ImGuiTreeNodeFlags_DefaultOpen))
        {
            changed |= ImGui::SliderInt("Substeps / frame", &m_ballParams.substeps, 1, 40);
            HelpTooltip("XPBD substeps per physics step; substep dt = step / substeps.\n"
                        "More substeps = stiffer, more accurate, more work.");
            changed |= ImGui::SliderInt("Iterations / substep", &m_ballParams.solver_iterations, 1, 16);
            HelpTooltip("Constraint iterations per substep. XPBD prefers many substeps\n"
                        "with 1 iteration over few substeps with many iterations.");
            float timestep_ms = m_ballParams.frame_timestep * 1000.0f;
            if (ImGui::SliderFloat("Physics step (ms)", &timestep_ms,
                                   1000.0f / 240.0f, 1000.0f / 30.0f, "%.2f"))
                m_ballParams.frame_timestep = timestep_ms / 1000.0f;
            HelpTooltip("Fixed physics step (Bullet scene: 16.67 ms = 1/60 s).");
            ImGui::SliderInt("Max steps / frame", &m_ballParams.max_frame_steps, 1, 16);
            HelpTooltip("Physics steps allowed per rendered frame; extra time is dropped\n"
                        "(no spiral of death).");
            ImGui::TreePop();
        }
        if (ImGui::TreeNodeEx("Constraints", ImGuiTreeNodeFlags_DefaultOpen))
        {
            changed |= ComplianceSlider("Edge compliance", &m_ballParams.edge_compliance,
                                        1e-8f, 1.0f, link_reference,
                                        "One distance constraint per mesh edge.");
            changed |= ImGui::Checkbox("Bending links", &m_ballParams.enable_bending);
            HelpTooltip("Bullet-style bending: distance links between nodes two edges apart\n"
                        "(generateBendingConstraints(2)). Applies immediately.");
            ImGui::BeginDisabled(!m_ballParams.enable_bending);
            changed |= ComplianceSlider("Bending compliance", &m_ballParams.bending_compliance,
                                        1e-8f, 10.0f, link_reference,
                                        "Links between nodes at graph distance 2.");
            ImGui::EndDisabled();
            changed |= ImGui::SliderFloat("Pressure (kPR)", &m_ballParams.pressure,
                                          0.0f, 100.0f, "%.1f");
            HelpTooltip("Bullet kPR: outward force area * kPR / volume on every node.\n"
                        "The Bullet ball uses 35. 0 disables it.");
            changed |= ImGui::Checkbox("Volume constraint", &m_ballParams.enable_volume);
            HelpTooltip("Global XPBD volume constraint (not used by the Bullet ball).\n"
                        "Applies immediately.");
            ImGui::BeginDisabled(!m_ballParams.enable_volume);
            changed |= ComplianceSlider("Volume compliance", &m_ballParams.volume_compliance,
                                        1e-8f, 1.0f, volume_reference,
                                        "Global volume constraint.");
            ImGui::EndDisabled();
            ImGui::TreePop();
        }
        if (ImGui::TreeNodeEx("Damping", 0))
        {
            changed |= ConstraintDampingSlider("Constraint damping", &m_ballParams.constraint_damping,
                                               m_ballParams.edge_compliance, h);
            changed |= ShapeDampingSlider("Shape damping", &m_ballParams.shape_damping);
            ImGui::TreePop();
        }
        if (ImGui::TreeNodeEx("Material and contacts", 0))
        {
            changed |= ImGui::SliderFloat("Mass (kg)", &m_ballParams.total_mass, 0.1f, 2.0f, "%.2f");
            changed |= ImGui::SliderFloat("Velocity damping", &m_ballParams.damping,
                                          0.0f, 0.1f, "%.5f", ImGuiSliderFlags_Logarithmic);
            HelpTooltip("Global damping (Bullet kDP style): v *= (1 - damping) once per substep.\n"
                        "Default 0.001 per substep = 0.005 per 1/60 s frame at 5 substeps.\n"
                        "Also slows free fall; higher = less wobble, faster settling.");
            changed |= ImGui::SliderFloat("Friction (kDF)", &m_ballParams.friction, 0.0f, 2.0f, "%.2f");
            HelpTooltip("Contact friction. Ground: friction * ground friction;\n"
                        "ball-box: max of both bodies (Bullet rules).");
            changed |= ImGui::SliderFloat("Ground friction", &m_ballParams.ground_friction,
                                          0.0f, 2.0f, "%.2f");
            changed |= ImGui::SliderFloat("Restitution", &m_ballParams.restitution, 0.0f, 1.0f, "%.2f");
            HelpTooltip("Bounciness of contacts. Bullet soft contacts have none (0).");
            changed |= ImGui::SliderFloat("Contact margin (m)", &m_ballParams.contact_margin,
                                          0.0f, 0.2f, "%.3f");
            HelpTooltip("Bullet collision margin: nodes rest this far from surfaces.");
            changed |= ImGui::SliderFloat("Contact compliance", &m_ballParams.contact_compliance,
                                          0.0f, 1e-2f, "%.2e", ImGuiSliderFlags_Logarithmic);
            HelpTooltip("0 = hard contact. Higher = softer contact (more sinking).");
            ImGui::TreePop();
        }
        if (ImGui::TreeNodeEx("Mesh", 0))
        {
            int mesh_type = m_ballParams.mesh_type;
            const char* mesh_names[] = {"Icosphere", "Bullet ellipsoid"};
            if (ImGui::Combo("Mesh", &mesh_type, mesh_names, 2))
            {
                m_ballParams.mesh_type = mesh_type;
                m_ballParams.mesh_resolution =
                    mesh_type == SOFT_SPHERE_MESH_ICOSPHERE ? 5 : 256;
            }
            if (m_ballParams.mesh_type == SOFT_SPHERE_MESH_ICOSPHERE)
                ImGui::SliderInt("Frequency", &m_ballParams.mesh_resolution, 1, 16);
            else
                ImGui::SliderInt("Resolution (nodes - 3)", &m_ballParams.mesh_resolution, 16, 1024);
            const bool mesh_dirty = m_ballParams.mesh_type != m_activeMeshType ||
                                    m_ballParams.mesh_resolution != m_activeMeshResolution;
            if (mesh_dirty)
                ImGui::TextColored({1.0f, 0.8f, 0.2f, 1.0f}, "Reset required (mesh changed)");
            ImGui::TreePop();
        }
        if (ImGui::TreeNodeEx("Rendering", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Checkbox("Flat shading", &m_ballParams.flat_shading);
            HelpTooltip("Per-face normals like the Bullet scene; off = smooth normals.");
            ImGui::TreePop();
        }

        if (changed && m_ball != nullptr && !ApplyParameters())
            spdlog::error("[XPBD] Failed to apply ball parameters");

        ImGui::Separator();
        if (ImGui::Button("Bullet preset"))
        {
            const bool flat = m_ballParams.flat_shading;
            m_ballParams = BulletPreset();
            m_ballParams.flat_shading = flat;
            ResetSimulation();
        }
        HelpTooltip("Calibrated defaults that match the Bullet Soft Cube scene\n"
                    "(resets the scene).");
        ImGui::SameLine();
        if (ImGui::Button("Reset ball"))
            ResetBall();
        ImGui::SameLine();
        if (ImGui::Button("Reset scene"))
            ResetSimulation();
        if (m_ballParams.mesh_type != m_activeMeshType ||
            m_ballParams.mesh_resolution != m_activeMeshResolution)
            ImGui::TextColored({1.0f, 0.8f, 0.2f, 1.0f},
                               "Mesh changed: press Reset ball to apply");
    }

    if (ImGui::CollapsingHeader("Box"))
        DrawBoxPanel();

    if (ImGui::CollapsingHeader("Debug metrics"))
    {
        if (ImGui::Checkbox("Record CSV", &m_recordMetrics) && m_recordMetrics)
            StartRecording();
        HelpTooltip("Resets the scene and logs ball (and box) metrics every physics step.\n"
                    "Saved automatically after the duration below.");
        ImGui::Checkbox("Log box too", &m_recordBox);
        HelpTooltip("Second CSV for the box: time, com_y, bbox height, volume / rest volume,\n"
                    "max speed, shape_error (rotation-invariant deformation).");
        ImGui::SliderFloat("Duration (s)", &m_recordSeconds, 1.0f, 30.0f, "%.0f");
        ImGui::Text("File: %s", m_metricsPath.c_str());
        if (m_recordBox)
            ImGui::Text("Box file: %s", m_boxMetricsPath.c_str());
        if (!m_recorder.Empty() && ImGui::Button("Save now"))
            SaveMetrics();
        if (!m_metricsStatus.empty())
            ImGui::TextWrapped("%s", m_metricsStatus.c_str());
    }
    ImGui::End();
}

void XpbdSoftBodyScene::DrawBoxPanel()
{
    const size_t node_count = m_cube != nullptr ? m_api.softBodyGetNodeCount(m_cube) : 0;
    const size_t triangle_count = m_cube != nullptr ? m_api.softBodyGetFaceCount(m_cube) : 0;
    ImGui::Text("Vertices: %zu  Triangles: %zu", node_count, triangle_count);
    if (m_cube != nullptr)
        ImGui::Text("Edge links: %zu  Bending links: %zu  Volume: 1 (%s)",
                    m_api.softBodyGetEdgeConstraintCount(m_cube),
                    m_api.softBodyGetBendingConstraintCount(m_cube),
                    m_boxParams.enable_volume ? "on" : "off");
    HelpTooltip("Bullet-like convex hull: 12 box edges + 6 face diagonals, no bending\n"
                "links, one global volume constraint over the closed surface.");

    const float h = m_ballParams.frame_timestep / std::max(1, m_ballParams.substeps);
    const float mean_w = m_cube != nullptr ? m_api.softBodyGetMeanInverseMass(m_cube) : 0.0f;
    const float link_reference = h * h * 2.0f * mean_w;
    const float side = 2.0f * xpbd_scene::kBoxHalfExtent;
    const float area = 6.0f * side * side;
    const float volume_reference =
        node_count > 0 ? h * h * mean_w * area * area / static_cast<float>(node_count) : 0.0f;

    bool changed = false;
    if (ImGui::TreeNodeEx("Box constraints", ImGuiTreeNodeFlags_DefaultOpen))
    {
        changed |= ComplianceSlider("Edge compliance##box", &m_boxParams.edge_compliance,
                                    1e-8f, 1.0f, link_reference,
                                    "18 links (box edges + face diagonals).\n"
                                    "kLST 0.08 mapping: 2.81e-3 at 1/60 s, 1.12e-4 at 1/300 s.");
        changed |= ImGui::Checkbox("Volume constraint##box", &m_boxParams.enable_volume);
        HelpTooltip("Global XPBD volume constraint C = V - factor * V_rest.\n"
                    "Our equivalent of Bullet's kPR = 12: keeps the box inflated and firm.");
        ImGui::BeginDisabled(!m_boxParams.enable_volume);
        changed |= ComplianceSlider("Box volume compliance", &m_boxParams.volume_compliance,
                                    1e-10f, 1.0f, volume_reference,
                                    "Global volume constraint of the closed box surface.");
        changed |= ImGui::SliderFloat("Box pressure factor", &m_boxParams.volume_rest_scale,
                                      0.5f, 1.5f, "%.3f");
        HelpTooltip("Target volume = factor * rest volume. 1 = rest shape,\n"
                    ">1 inflates (firmer, rounder), <1 deflates.");
        ImGui::EndDisabled();
        changed |= ImGui::SliderFloat("Pressure (kPR)##box", &m_boxParams.pressure,
                                      0.0f, 100.0f, "%.1f");
        HelpTooltip("Bullet kPR force (area * kPR / volume per node). The Bullet box uses 12;\n"
                    "with the volume constraint on it is not needed (0).");
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx("Box damping", ImGuiTreeNodeFlags_DefaultOpen))
    {
        changed |= ConstraintDampingSlider("Constraint damping##box",
                                           &m_boxParams.constraint_damping,
                                           m_boxParams.edge_compliance, h);
        changed |= ShapeDampingSlider("Shape damping##box", &m_boxParams.shape_damping);
        changed |= ImGui::SliderFloat("Velocity damping##box", &m_boxParams.damping,
                                      0.0f, 0.1f, "%.5f", ImGuiSliderFlags_Logarithmic);
        HelpTooltip("Global damping: v *= (1 - damping) once per substep. Also slows the\n"
                    "fall (0.01 lands ~0.4 s later). Default 0.0002 = Bullet kDP 0.001 per frame.");
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx("Box material and contacts", 0))
    {
        changed |= ImGui::SliderFloat("Mass (kg)##box", &m_boxParams.total_mass, 0.5f, 10.0f, "%.2f");
        changed |= ImGui::SliderInt("Iterations / substep##box", &m_boxParams.solver_iterations, 1, 16);
        changed |= ImGui::SliderFloat("Friction (kDF)##box", &m_boxParams.friction, 0.0f, 2.0f, "%.2f");
        changed |= ImGui::SliderFloat("Restitution##box", &m_boxParams.restitution, 0.0f, 1.0f, "%.2f");
        changed |= ImGui::SliderFloat("Contact margin (m)##box", &m_boxParams.contact_margin,
                                      0.0f, 0.2f, "%.3f");
        changed |= ImGui::SliderFloat("Contact compliance##box", &m_boxParams.contact_compliance,
                                      0.0f, 1e-2f, "%.2e", ImGuiSliderFlags_Logarithmic);
        ImGui::TreePop();
    }
    if (changed && m_cube != nullptr && !ApplyParameters())
        spdlog::error("[XPBD] Failed to apply box parameters");

    ImGui::Separator();
    if (ImGui::Button("Box defaults"))
    {
        m_boxParams = BoxPreset();
        ResetSimulation();
    }
    HelpTooltip("Tuned box (resets the scene).");
    ImGui::SameLine();
    if (ImGui::Button("Old box"))
    {
        m_boxParams = LegacyBoxPreset();
        ResetSimulation();
    }
    HelpTooltip("Box as before it got its own parameters (wobbly; resets the scene).");
    ImGui::SameLine();
    if (ImGui::Button("Reset scene##box"))
        ResetSimulation();
}

SoftBody* XpbdSoftBodyScene::CreateBall()
{
    const SoftSphereDesc desc = ToBallDesc(m_ballParams);
    return m_api.softBodyCreateSphereEx(m_world, &desc);
}

SoftBody* XpbdSoftBodyScene::CreateBox()
{
    const SoftBodyParams params = ToBoxBodyParams(m_boxParams);
    return m_api.softBodyCreateCubeEx(
        m_world,
        {xpbd_scene::kBoxCenter[0], xpbd_scene::kBoxCenter[1], xpbd_scene::kBoxCenter[2]},
        {xpbd_scene::kBoxHalfExtent, xpbd_scene::kBoxHalfExtent, xpbd_scene::kBoxHalfExtent},
        &params);
}

bool XpbdSoftBodyScene::ApplyParameters()
{
    // World settings (substeps, ground friction) are shared; each body gets
    // only its own parameter set.
    const SoftWorldSettings settings = ToWorldSettings(m_ballParams);
    bool ok = m_api.softWorldSetSettings(m_world, &settings) != 0;
    if (m_ball != nullptr)
    {
        const SoftBodyParams ball = ToBallBodyParams(m_ballParams);
        ok &= m_api.softBodySetParams(m_ball, &ball) != 0;
    }
    if (m_cube != nullptr)
    {
        const SoftBodyParams box = ToBoxBodyParams(m_boxParams);
        ok &= m_api.softBodySetParams(m_cube, &box) != 0;
    }
    return ok;
}

bool XpbdSoftBodyScene::RebuildBallMesh()
{
    const size_t node_count = m_api.softBodyGetNodeCount(m_ball);
    const size_t index_count = m_api.softBodyGetFaceCount(m_ball) * 3;
    std::vector<SoftVec3> positions(node_count);
    std::vector<unsigned int> indices(index_count);
    if (m_api.softBodyCopyNodePositions(m_ball, positions.data(), node_count) != node_count ||
        m_api.softBodyCopyIndices(m_ball, indices.data(), index_count) != index_count)
    {
        spdlog::error("[XPBD] Failed to read ball mesh data");
        return false;
    }
    std::vector<XpbdSurfaceVertex> vertices(index_count);
    UpdateSurfaceVertices(positions, indices, m_ballParams.flat_shading,
                          m_ballNodeNormals, vertices);
    std::vector<unsigned int> draw_indices(index_count);
    std::iota(draw_indices.begin(), draw_indices.end(), 0u);
    auto mesh = CreateDynamicSurfaceMesh(vertices, draw_indices);

    m_ballPositions = std::move(positions);
    m_ballIndices = std::move(indices);
    m_ballVertices = std::move(vertices);
    if (m_ballMesh == nullptr)
        m_ballMesh = std::move(mesh);
    else
        *m_ballMesh = std::move(*mesh); // keep the RenderItem's pointer valid
    m_activeMeshType = m_ballParams.mesh_type;
    m_activeMeshResolution = m_ballParams.mesh_resolution;
    return true;
}

void XpbdSoftBodyScene::ResetBall()
{
    SoftBody* replacement = CreateBall();
    if (replacement == nullptr)
    {
        spdlog::error("[XPBD] Could not recreate ball with current parameters");
        return;
    }
    if (m_ball != nullptr)
        m_api.softBodyDestroy(m_ball);
    m_ball = replacement;
    RebuildBallMesh();
}

void XpbdSoftBodyScene::ResetSimulation()
{
    if (m_world != nullptr)
        m_api.softWorldDestroy(m_world);
    m_world = m_api.softWorldCreate({0.0f, xpbd_scene::kGravityY, 0.0f});
    const SoftWorldSettings settings = ToWorldSettings(m_ballParams);
    m_api.softWorldSetSettings(m_world, &settings);
    m_cube = CreateBox();
    m_ball = CreateBall();
    m_accumulator = 0.0f;
    m_simTime = 0.0f;
    m_droppedFrames = 0;
    m_physicsStats = {};
    if (m_cube != nullptr && m_cubeMesh != nullptr)
        UpdateBodyMesh(m_cube, m_cubeVertices, *m_cubeMesh);
    if (m_ball != nullptr)
        RebuildBallMesh();
    if (m_recordMetrics)
    {
        std::vector<SoftVec3> positions(m_ballPositions);
        m_recorder.Begin(positions, m_ballIndices, m_ballParams.total_mass);
        if (m_recordBox && m_cube != nullptr)
        {
            m_boxScratch.resize(m_api.softBodyGetNodeCount(m_cube));
            std::vector<unsigned int> box_indices(m_api.softBodyGetFaceCount(m_cube) * 3);
            m_api.softBodyCopyNodePositions(m_cube, m_boxScratch.data(), m_boxScratch.size());
            m_api.softBodyCopyIndices(m_cube, box_indices.data(), box_indices.size());
            m_boxRecorder.Begin(m_boxScratch, box_indices, m_boxParams.total_mass);
        }
        RecordMetrics();
    }
}

bool XpbdSoftBodyScene::Setup()
{
    SetSceneName("XPBD Soft Body");
    SetClearColor({0.025f, 0.035f, 0.055f, 1.0f});
    SetSkyboxVisible(false);
    SetAmbientLight({0.12f, 0.13f, 0.16f}, 1.0f);
    PointLight light;
    light.position = {3.5f, 8.0f, 5.0f};
    light.intensity = 35.0f;
    light.color = {1.0f, 0.92f, 0.82f};
    light.radius = 18.0f;
    light.name = "Showcase key light";
    GetLights().AddPointLight(light);

    if (!m_api.Load())
        return false;
    if (!m_api.HasExtendedApi())
    {
        spdlog::error("[XPBD] Adapter DLL is too old (missing extended API)");
        return false;
    }

    m_shader = std::make_unique<ShaderProgram>(
        "assets/shaders/basic.vert", "assets/shaders/basic.frag");
    if (!m_shader->IsValid())
    {
        spdlog::error("[XPBD] Showcase shader failed to load");
        return false;
    }
    m_ballShader = std::make_unique<ShaderProgram>(
        "assets/shaders/xpbd_ball.vert", "assets/shaders/xpbd_ball.frag");
    if (!m_ballShader->IsValid())
    {
        spdlog::error("[XPBD] Ball shader failed to load");
        return false;
    }

    Camera camera(CameraMode::FreeFly);
    camera.SetPosition({0.0f, 4.0f, 12.0f});
    camera.SetTarget({0.0f, 2.0f, 0.0f});
    SetCamera(camera);

    PrimitiveMeshData ground = GenerateQuad({
        .colorMode = ColorMode::Solid,
        .baseColor = {0.22f, 0.28f, 0.34f},
        .doubleSided = true,
    });
    m_groundMesh = std::make_unique<MeshBuffer>(ground.CreateMeshBuffer());
    RenderItem ground_item;
    ground_item.mesh = m_groundMesh.get();
    ground_item.shader = m_shader.get();
    ground_item.transform.SetScale({12.0f, 12.0f, 12.0f});
    ground_item.transform.SetRotationEulerDegrees({-90.0f, 0.0f, 0.0f});
    AddObject(ground_item);

    m_world = m_api.softWorldCreate({0.0f, xpbd_scene::kGravityY, 0.0f});
    if (m_world == nullptr)
    {
        spdlog::error("[XPBD] softWorldCreate returned null");
        return false;
    }
    const SoftWorldSettings settings = ToWorldSettings(m_ballParams);
    m_api.softWorldSetSettings(m_world, &settings);
    m_cube = CreateBox();
    m_ball = CreateBall();
    if (m_cube == nullptr || m_ball == nullptr)
    {
        spdlog::error("[XPBD] Body creation failed (cube={}, ball={})",
                      static_cast<const void*>(m_cube),
                      static_cast<const void*>(m_ball));
        m_api.softWorldDestroy(m_world);
        m_cube = nullptr;
        m_ball = nullptr;
        m_world = nullptr;
        return false;
    }

    m_cubePositions.resize(m_api.softBodyGetNodeCount(m_cube));
    std::vector<unsigned int> cube_indices(m_api.softBodyGetFaceCount(m_cube) * 3);
    m_api.softBodyCopyNodePositions(m_cube, m_cubePositions.data(), m_cubePositions.size());
    m_api.softBodyCopyIndices(m_cube, cube_indices.data(), cube_indices.size());
    m_cubeVertices.resize(m_cubePositions.size());
    for (size_t i = 0; i < m_cubePositions.size(); ++i)
        m_cubeVertices[i] = {ToGlm(m_cubePositions[i]), kBoxColor};
    m_cubeMesh = CreateDynamicMesh(m_cubeVertices, cube_indices);
    RenderItem cube_item;
    cube_item.mesh = m_cubeMesh.get();
    cube_item.shader = m_shader.get();
    cube_item.flags.castShadow = false;
    AddObject(cube_item);

    if (!RebuildBallMesh())
        return false;
    RenderItem ball_item;
    ball_item.mesh = m_ballMesh.get();
    ball_item.shader = m_ballShader.get();
    ball_item.flags.castShadow = false;
    AddObject(ball_item);
    return true;
}

void XpbdSoftBodyScene::UpdateBallMesh()
{
    if (m_ball == nullptr || m_ballMesh == nullptr)
        return;
    if (m_api.softBodyCopyNodePositions(m_ball, m_ballPositions.data(), m_ballPositions.size()) !=
        m_ballPositions.size())
        return;
    UpdateSurfaceVertices(m_ballPositions, m_ballIndices, m_ballParams.flat_shading,
                          m_ballNodeNormals, m_ballVertices);
    m_ballMesh->UpdateVertexData(
        m_ballVertices.data(),
        static_cast<GLsizeiptr>(m_ballVertices.size() * sizeof(XpbdSurfaceVertex)));
}

void XpbdSoftBodyScene::UpdateBodyMesh(SoftBody* body,
                                       std::vector<VertexPC>& vertices,
                                       MeshBuffer& mesh)
{
    if (m_api.softBodyCopyNodePositions(body, m_cubePositions.data(), m_cubePositions.size()) !=
        m_cubePositions.size())
        return;
    for (size_t i = 0; i < m_cubePositions.size(); ++i)
        vertices[i].position = ToGlm(m_cubePositions[i]);
    mesh.UpdateVertexData(vertices.data(),
                          static_cast<GLsizeiptr>(vertices.size() * sizeof(VertexPC)));
}

void XpbdSoftBodyScene::StartRecording()
{
    m_metricsStatus = "Recording...";
    ResetSimulation(); // starts the recorder from the initial state
}

void XpbdSoftBodyScene::RecordMetrics()
{
    float box_top = -1e9f;
    if (m_cube != nullptr)
    {
        m_boxScratch.resize(m_api.softBodyGetNodeCount(m_cube));
        m_api.softBodyCopyNodePositions(m_cube, m_boxScratch.data(), m_boxScratch.size());
        for (const auto& p : m_boxScratch)
            box_top = std::max(box_top, p.y);
    }
    const float dt = m_recorder.Rows().empty() ? 0.0f : m_ballParams.frame_timestep;
    m_api.softBodyCopyNodePositions(m_ball, m_ballPositions.data(), m_ballPositions.size());
    m_recorder.Record(m_simTime, dt, m_ballPositions, box_top);
    if (m_recordBox && m_cube != nullptr)
        m_boxRecorder.Record(m_simTime, dt, m_boxScratch, 0.0f);
    if (m_simTime + 1e-4f >= m_recordSeconds)
    {
        SaveMetrics();
        m_recordMetrics = false;
    }
}

void XpbdSoftBodyScene::SaveMetrics()
{
    if (!m_recorder.WriteCsv(m_metricsPath))
    {
        m_metricsStatus = "Could not write " + m_metricsPath;
        return;
    }
    const SoftBodyMetricsSummary s = m_recorder.Summarize();
    char buffer[512];
    std::snprintf(buffer, sizeof(buffer),
                  "Saved %zu rows. First contact %.2f s, max compression %.2f, "
                  "final height %.2f, width %.2f x %.2f, volume %.3f",
                  m_recorder.Rows().size(), s.first_contact_time, s.max_compression,
                  s.final_height, s.final_width_x, s.final_width_z, s.final_volume_ratio);
    m_metricsStatus = buffer;
    if (m_recordBox && !m_boxRecorder.Empty())
    {
        if (!m_boxRecorder.WriteCsv(m_boxMetricsPath))
        {
            m_metricsStatus += "\nCould not write " + m_boxMetricsPath;
        }
        else
        {
            const SoftBodyLandingSummary b =
                AnalyzeLanding(m_boxRecorder.Rows(), m_boxRecorder.RestHeight());
            std::snprintf(buffer, sizeof(buffer),
                          "\nBox: landing %.2f s, max compression %.1f %%, oscillations %d, "
                          "settled %.2f s after landing, peak strain %.1f %%",
                          b.landing_time, 100.0f * b.max_compression, b.oscillations,
                          b.settling_time, 100.0f * b.peak_shape_error);
            m_metricsStatus += buffer;
        }
    }
    spdlog::info("[XPBD] Metrics: {}", m_metricsStatus);
}

void XpbdSoftBodyScene::OnUpdate(float deltaTime, IInputProvider& input)
{
    UpdateStandardCameraAndPlayer(deltaTime, input, m_playerPosition, m_moveDirection);
    if (m_world == nullptr)
        return;

    // Fixed-step accumulator like the Bullet scene. Each physics step runs
    // `substeps` XPBD substeps inside softWorldStep. At most max_frame_steps
    // steps per rendered frame; the rest of the time is dropped.
    const float step = m_ballParams.frame_timestep;
    m_accumulator = std::min(m_accumulator + deltaTime, 0.25f);
    int steps = 0;
    while (m_accumulator >= step && steps < m_ballParams.max_frame_steps)
    {
        m_api.softWorldStep(m_world, step);
        m_api.softWorldGetStats(m_world, &m_physicsStats);
        m_accumulator -= step;
        m_simTime += step;
        ++steps;
        if (m_recordMetrics)
            RecordMetrics();
    }
    if (m_accumulator >= step)
    {
        m_droppedFrames += static_cast<int>(m_accumulator / step);
        m_accumulator = std::fmod(m_accumulator, step);
    }

    if (steps > 0)
    {
        UpdateBodyMesh(m_cube, m_cubeVertices, *m_cubeMesh);
        UpdateBallMesh();
    }
}
