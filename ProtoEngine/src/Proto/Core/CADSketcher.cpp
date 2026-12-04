#include "protopch.hpp"
#ifndef PROTO_PLATFORM_ANDROID

    #include "CADSketcher.hpp"
    #include "CADTessellator.hpp"
    #include "ComponentTypes.hpp"
    #include "Entity.hpp"
    #include "Scene.hpp"
    #include "ResourceTypes.hpp"
    #include "ResourceManager.hpp"
    #include "ServiceLocator.hpp"
    #include "Renderer/RendererPipeline.hpp"

    #include <imgui.h>
    #include <ImGuizmo.h>
    #include <cmath>
    #include <format>

    #include <BRepBuilderAPI_MakeEdge.hxx>
    #include <BRepBuilderAPI_MakeWire.hxx>
    #include <BRepBuilderAPI_MakeFace.hxx>
    #include <BRepPrimAPI_MakePrism.hxx>
    #include <BRepPrimAPI_MakeCylinder.hxx>
    #include <gp_Pnt.hxx>
    #include <gp_Vec.hxx>
    #include <gp_Ax2.hxx>
    #include <gp_Dir.hxx>
    #include <BRepPrimAPI_MakeBox.hxx>

    namespace Proto
    {
        void CADComponent::RebuildMesh()
        {
            Entity* owner = GetOwner();
            if (!owner || Shape.IsNull()) return;

            auto* modelComp = owner->GetComponent<ModelComponent>();
            if (!modelComp || !modelComp->GetModelHandle().IsValid()) return;

            Model* model = modelComp->GetModelHandle().Get();
            if (!model) return;

            VulkanRenderer::Get().GetLogicalDevice().waitIdle();

            model->doUnload();

            CADTessellationOptions opts{};
            opts.unitScaleToMeters = UnitScaleToMeters;
            opts.linearDeflection = LinearDeflection;
            opts.angularDeflection = AngularDeflection;
            CADTessellator::PopulateModelFromShape(*model, Shape, opts, &SlotMaterials, &FaceMaterialMap);

            CADTessellator::ExtractEdgeSegments(Shape, UnitScaleToMeters, EdgeSegments, AngularDeflection, LinearDeflection);
            CADTessellator::ComputeMassProperties(Shape, UnitScaleToMeters, CachedVolumeM3, CachedAreaM2);
        }

        bool CADSketcher::RaycastGridPlane(
            const glm::vec2& mouseScreen,
            const glm::vec2& viewportMin,
            const glm::vec2& viewportSize,
            CameraComponent* camera,
            float planeY,
            bool snapToGrid,
            float unitScaleMeters,
            glm::vec3& outHitWorld)
        {
            if (!camera || viewportSize.x <= 0.0f || viewportSize.y <= 0.0f) return false;

            float u = (mouseScreen.x - viewportMin.x) / viewportSize.x;
            float v = (mouseScreen.y - viewportMin.y) / viewportSize.y;
            if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;

            // Vulkan NDC: X in [-1, 1], Y in [-1, 1] (top = -1, bottom = +1)
            float ndcX = u * 2.0f - 1.0f;
            float ndcY = v * 2.0f - 1.0f;

            glm::mat4 invViewProj = glm::inverse(camera->GetProjectionMatrix() * camera->GetViewMatrix());
            glm::vec4 nearClip = invViewProj * glm::vec4(ndcX, ndcY, 0.0f, 1.0f);
            glm::vec4 farClip = invViewProj * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
            if (std::abs(nearClip.w) < 1e-6f || std::abs(farClip.w) < 1e-6f) return false;

            glm::vec3 rayOrigin = glm::vec3(nearClip) / nearClip.w;
            glm::vec3 rayEnd = glm::vec3(farClip) / farClip.w;
            glm::vec3 rayDir = glm::normalize(rayEnd - rayOrigin);

            if (std::abs(rayDir.y) < 1e-5f) return false;
            float t = (planeY - rayOrigin.y) / rayDir.y;
            if (t <= 0.0f || t > 500.0f) return false;

            glm::vec3 hit = rayOrigin + rayDir * t;
            hit.y = planeY;

            if (snapToGrid && unitScaleMeters > 1e-6f) {
                hit.x = std::round(hit.x / unitScaleMeters) * unitScaleMeters;
                hit.z = std::round(hit.z / unitScaleMeters) * unitScaleMeters;
            }

            outHitWorld = hit;
            return true;
        }

        bool CADSketcher::RaycastCADSurface(
            const glm::vec2& mouseScreen,
            const glm::vec2& viewportMin,
            const glm::vec2& viewportSize,
            CameraComponent* camera,
            glm::vec3& outHitWorld,
            Entity*& outHitEntity)
        {
            outHitEntity = nullptr;
            if (!camera || viewportSize.x <= 0.0f || viewportSize.y <= 0.0f) return false;

            float u = (mouseScreen.x - viewportMin.x) / viewportSize.x;
            float v = (mouseScreen.y - viewportMin.y) / viewportSize.y;
            if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;

            float ndcX = u * 2.0f - 1.0f;
            float ndcY = v * 2.0f - 1.0f;

            glm::mat4 invViewProj = glm::inverse(camera->GetProjectionMatrix() * camera->GetViewMatrix());
            glm::vec4 nearClip = invViewProj * glm::vec4(ndcX, ndcY, 0.0f, 1.0f);
            glm::vec4 farClip = invViewProj * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
            if (std::abs(nearClip.w) < 1e-6f || std::abs(farClip.w) < 1e-6f) return false;

            glm::vec3 rayOriginW = glm::vec3(nearClip) / nearClip.w;
            glm::vec3 rayDirW = glm::normalize((glm::vec3(farClip) / farClip.w) - rayOriginW);

            float closestDist = std::numeric_limits<float>::max();
            bool foundHit = false;

            for (Entity* entity : Entity::GetActiveSceneEntities()) {
                if (!entity || !entity->GetComponent<CADComponent>()) continue;
                auto* trans = entity->GetComponent<TransformComponent>();
                auto* modelComp = entity->GetComponent<ModelComponent>();
                if (!trans || !modelComp || !modelComp->GetModelHandle().IsValid()) continue;

                Model* model = modelComp->GetModelHandle().Get();
                if (!model) continue;

                glm::mat4 worldMat = trans->GetWorldTransformMatrix();
                glm::mat4 invWorld = glm::inverse(worldMat);

                glm::vec3 origL = glm::vec3(invWorld * glm::vec4(rayOriginW, 1.0f));
                glm::vec3 dirL = glm::vec3(invWorld * glm::vec4(rayDirW, 0.0f));

                for (Node* node : model->linearNodes) {
                    if (!node || !node->mesh) continue;
                    const auto& verts = node->mesh->GetRawVertices();
                    const auto& idxs = node->mesh->GetRawIndices();
                    const size_t triCount = idxs.size() / 3;

                    for (size_t t = 0; t != triCount; ++t) {
                        const glm::vec3& v0 = verts[idxs[t * 3]].pos;
                        const glm::vec3& v1 = verts[idxs[t * 3 + 1]].pos;
                        const glm::vec3& v2 = verts[idxs[t * 3 + 2]].pos;

                        glm::vec3 e1 = v1 - v0;
                        glm::vec3 e2 = v2 - v0;
                        glm::vec3 h = glm::cross(dirL, e2);
                        float a = glm::dot(e1, h);
                        if (std::abs(a) < 1e-7f) continue;

                        float f = 1.0f / a;
                        glm::vec3 s = origL - v0;
                        float baryU = f * glm::dot(s, h);
                        if (baryU < 0.0f || baryU > 1.0f) continue;

                        glm::vec3 q = glm::cross(s, e1);
                        float baryV = f * glm::dot(dirL, q);
                        if (baryV < 0.0f || baryU + baryV > 1.0f) continue;

                        float tHit = f * glm::dot(e2, q);
                        if (tHit > 1e-4f) {
                            glm::vec3 hitW = glm::vec3(worldMat * glm::vec4(origL + dirL * tHit, 1.0f));
                            float distW = glm::distance(rayOriginW, hitW);
                            if (distW < closestDist) {
                                closestDist = distW;
                                outHitWorld = hitW;
                                outHitEntity = entity;
                                foundHit = true;
                            }
                        }
                    }
                }
            }
            return foundHit;
        }

        // Möller–Trumbore Ray-Triangle Hit on Scene CAD Meshes
        static Entity* SpawnExtrudedCADEntity(
            Scene& scene,
            const std::string& baseName,
            const TopoDS_Shape& shape,
            const glm::vec3& pivotWorld)
        {
            if (shape.IsNull()) return nullptr;

            static int cadSolidCounter = 1;
            std::string modelId = std::format("{}_{}", baseName, cadSolidCounter++);

            auto model = std::make_shared<Model>(modelId);
            CADTessellationOptions opts{};
            opts.unitScaleToMeters = 1.0f; // Sketcher builds directly in world meters
            opts.linearDeflection = 0.0015;
            if (!CADTessellator::PopulateModelFromShape(*model, shape, opts)) {
                return nullptr;
            }

            struct ResourceAccessor : public Resource { static void Confirm(Resource* r) { r->loaded = true; } };
            ResourceAccessor::Confirm(model.get());

            auto& resMgr = ServiceLocator::Get<ResourceManager>();
            resMgr.RegisterExternal<Model>(modelId, model);
            auto handle = resMgr.Load<Model>(modelId);

            Entity* entity = scene.CreateEntity(modelId);
            auto* trans = entity->AddComponent<TransformComponent>();
            trans->SetPosition(pivotWorld);
            entity->AddComponent<ModelComponent>(handle);

            auto* cadComp = entity->AddComponent<CADComponent>();
            cadComp->Shape = shape;
            cadComp->UnitScaleToMeters = 1.0f;

            cadComp->RebuildMesh();

            entity->Initialize();
            return entity;
        }

        Entity* CADSketcher::UpdateAndDrawOverlay(
            bool isViewportHovered,
            const glm::vec2& viewportMin,
            const glm::vec2& viewportSize,
            CameraComponent* camera,
            SceneRenderer& renderer,
            Scene& scene,
            Entity* selectedEntity)
        {
            if (ActiveTool == SketchTool::None || !camera) return nullptr;

            if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                HasStartPoint = false;
                ActiveTool = SketchTool::None;
                return nullptr;
            }

            ImVec2 mouseIm = ImGui::GetMousePos();
            glm::vec2 mouseScreen(mouseIm.x, mouseIm.y);

            ImDrawList* drawList = ImGui::GetWindowDrawList();
            glm::mat4 viewProj = camera->GetProjectionMatrix() * camera->GetViewMatrix();
            auto worldToScreen = [&](const glm::vec3& wp, ImVec2& outScr) -> bool {
                glm::vec4 clip = viewProj * glm::vec4(wp, 1.0f);
                if (!(clip.w > 0.001f)) return false;
                glm::vec3 ndc = glm::vec3(clip) / clip.w;
                outScr.x = viewportMin.x + (ndc.x * 0.5f + 0.5f) * viewportSize.x;
                outScr.y = viewportMin.y + (ndc.y * 0.5f + 0.5f) * viewportSize.y;
                return true;
                };

            // Mode 1: Pick Face Elevation Plane
            if (ActiveTool == SketchTool::PickPlane) {
                glm::vec3 surfHit{};
                Entity* hitEnt = nullptr;
                if (RaycastCADSurface(mouseScreen, viewportMin, viewportSize, camera, surfHit, hitEnt)) {
                    ImVec2 scr;
                    if (worldToScreen(surfHit, scr)) {
                        drawList->AddCircleFilled(scr, 6.0f, IM_COL32(255, 210, 50, 255));
                        drawList->AddCircle(scr, 11.0f, IM_COL32(40, 230, 245, 255), 20, 2.0f);
                        std::string label = std::format("Plane Y = {:.3f} m ({})", surfHit.y, hitEnt->GetName());
                        drawList->AddText(ImVec2(scr.x + 14.0f, scr.y - 8.0f), IM_COL32(255, 245, 180, 255), label.c_str());
                    }

                    if (isViewportHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGuizmo::IsOver()) {
                        renderer.m_GridPlaneY = surfHit.y;
                        TargetEntity = hitEnt;
                        ActiveTool = SketchTool::None;
                        return hitEnt;
                    }
                }
                return nullptr;
            }

            // Mode 2: Sketch Rectangle or Circle on active GridPlaneY
            glm::vec3 hitWorld{};
            bool hasHit = RaycastGridPlane(
                mouseScreen, viewportMin, viewportSize, camera,
                renderer.m_GridPlaneY, renderer.m_SnapToGrid, renderer.GetGridUnitScaleMeters(), hitWorld
            );

            if (hasHit) {
                CurrentPointWorld = hitWorld;
            }

            ImVec2 curScr;
            if (hasHit && worldToScreen(CurrentPointWorld, curScr)) {
                drawList->AddCircleFilled(curScr, 5.0f, IM_COL32(40, 230, 245, 255));
                drawList->AddCircle(curScr, 9.0f, IM_COL32(255, 255, 255, 200), 16, 1.5f);
            }

            bool isCut = (BooleanAction == SketchBooleanAction::CutTarget);
            float signedDepth = isCut ? -ExtrudeDepth : ExtrudeDepth;

            if (HasStartPoint) {
                ImU32 baseCol = IM_COL32(40, 230, 245, 255);
                ImU32 extrudeCol = isCut ? IM_COL32(255, 95, 95, 240) : IM_COL32(255, 200, 60, 230);
                glm::vec3 depthOffset(0.0f, signedDepth, 0.0f);

                if (ActiveTool == SketchTool::RectangleExtrude) {
                    glm::vec3 p0 = StartPointWorld;
                    glm::vec3 p2 = CurrentPointWorld;
                    glm::vec3 p1(p2.x, p0.y, p0.z);
                    glm::vec3 p3(p0.x, p0.y, p2.z);

                    glm::vec3 basePts[4] = { p0, p1, p2, p3 };
                    for (int i = 0; i < 4; ++i) {
                        ImVec2 a, b, aTop, bTop;
                        if (worldToScreen(basePts[i], a) && worldToScreen(basePts[(i + 1) % 4], b)) {
                            drawList->AddLine(a, b, baseCol, 2.0f);
                        }
                        if (worldToScreen(basePts[i] + depthOffset, aTop) && worldToScreen(basePts[(i + 1) % 4] + depthOffset, bTop)) {
                            drawList->AddLine(aTop, bTop, extrudeCol, 2.0f);
                        }
                        if (worldToScreen(basePts[i], a) && worldToScreen(basePts[i] + depthOffset, aTop)) {
                            drawList->AddLine(a, aTop, extrudeCol, 1.5f);
                        }
                    }
                }
                else if (ActiveTool == SketchTool::CircleExtrude) {
                    float radius = glm::length(glm::vec2(CurrentPointWorld.x - StartPointWorld.x, CurrentPointWorld.z - StartPointWorld.z));
                    constexpr int segs = 48;
                    for (int i = 0; i < segs; ++i) {
                        float a0 = (static_cast<float>(i) / segs) * glm::two_pi<float>();
                        float a1 = (static_cast<float>(i + 1) / segs) * glm::two_pi<float>();
                        glm::vec3 b0 = StartPointWorld + glm::vec3(std::cos(a0) * radius, 0.0f, std::sin(a0) * radius);
                        glm::vec3 b1 = StartPointWorld + glm::vec3(std::cos(a1) * radius, 0.0f, std::sin(a1) * radius);

                        ImVec2 s0, s1, t0, t1;
                        if (worldToScreen(b0, s0) && worldToScreen(b1, s1)) {
                            drawList->AddLine(s0, s1, baseCol, 2.0f);
                        }
                        if (worldToScreen(b0 + depthOffset, t0) && worldToScreen(b1 + depthOffset, t1)) {
                            drawList->AddLine(t0, t1, extrudeCol, 2.0f);
                        }
                    }
                }
            }

            if (isViewportHovered && hasHit && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGuizmo::IsOver()) {
                if (!HasStartPoint) {
                    StartPointWorld = CurrentPointWorld;
                    HasStartPoint = true;
                    return nullptr;
                }
                else {
                    HasStartPoint = false;
                    Entity* created = nullptr;
                    float minY = isCut ? -ExtrudeDepth : 0.0f;

                    if (ActiveTool == SketchTool::RectangleExtrude) {
                        glm::vec3 center = (StartPointWorld + CurrentPointWorld) * 0.5f;
                        float halfW = std::abs(CurrentPointWorld.x - StartPointWorld.x) * 0.5f;
                        float halfD = std::abs(CurrentPointWorld.z - StartPointWorld.z) * 0.5f;
                        if (!(halfW > 1e-4f) || !(halfD > 1e-4f)) return nullptr;

                        TopoDS_Shape box = BRepPrimAPI_MakeBox(
                            gp_Pnt(-halfW, minY, -halfD),
                            halfW * 2.0,
                            ExtrudeDepth,
                            halfD * 2.0
                        ).Shape();
                        created = SpawnExtrudedCADEntity(scene, "CAD_BoxExtrude", box, center);
                    }
                    else if (ActiveTool == SketchTool::CircleExtrude) {
                        float radius = glm::length(glm::vec2(CurrentPointWorld.x - StartPointWorld.x, CurrentPointWorld.z - StartPointWorld.z));
                        if (!(radius > 1e-4f)) return nullptr;

                        gp_Ax2 axis(gp_Pnt(0.0, minY, 0.0), gp_Dir(0.0, 1.0, 0.0));
                        TopoDS_Shape cylinder = BRepPrimAPI_MakeCylinder(axis, radius, ExtrudeDepth).Shape();
                        created = SpawnExtrudedCADEntity(scene, "CAD_CylExtrude", cylinder, StartPointWorld);
                    }

                    if (!created) return nullptr;

                    // Resolve target entity for direct Fuse or Cut on face
                    Entity* boolTarget = (selectedEntity && selectedEntity->GetComponent<CADComponent>())
                        ? selectedEntity
                        : TargetEntity;

                    const auto& activeEnts = Entity::GetActiveSceneEntities();
                    if (boolTarget && std::find(activeEnts.begin(), activeEnts.end(), boolTarget) == activeEnts.end()) {
                        boolTarget = nullptr;
                    }

                    if (BooleanAction != SketchBooleanAction::NewSolid && boolTarget && boolTarget != created) {
                        auto op = (BooleanAction == SketchBooleanAction::FuseTarget)
                            ? CADTessellator::CADBooleanOp::Fuse
                            : CADTessellator::CADBooleanOp::Cut;
                        if (CADTessellator::BooleanOperation(boolTarget, created, op)) {
                            scene.DestroyEntity(created);
                            return boolTarget;
                        }
                    }

                    return created;
                }
                return nullptr;
            }
        }
    }
#endif