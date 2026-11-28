#pragma once
#ifndef PROTO_PLATFORM_ANDROID

#include <glm/glm.hpp>
//#include <string>

namespace Proto
{
    class CameraComponent;
    class SceneRenderer;
    class Scene;
    class Entity;

    enum class SketchTool {
        None = 0,
        RectangleExtrude, // Click corner 1 -> click corner 2 -> extrude solid prism
        CircleExtrude,    // Click center -> click radius -> extrude solid cylinder
    };

    class CADSketcher {
    public:
        SketchTool ActiveTool = SketchTool::None;
        float      ExtrudeDepth = 0.25f; // Default extrusion height in meters (20 cm)

        bool      HasStartPoint = false;
        glm::vec3 StartPointWorld{ 0.0f };
        glm::vec3 CurrentPointWorld{ 0.0f };

        // Raycasts screen mouse onto Y = planeY and snaps to active grid unit if Snap is enabled
        static bool RaycastGridPlane(
            const glm::vec2& mouseScreen,
            const glm::vec2& viewportMin,
            const glm::vec2& viewportSize,
            CameraComponent* camera,
            float planeY,
            bool snapToGrid,
            float unitScaleMeters,
            glm::vec3& outHitWorld
        );

        // Handles Viewport mouse clicks, draws live sketch preview overlay, and spawns solid CAD entity
        Entity* UpdateAndDrawOverlay(
            bool isViewportHovered,
            const glm::vec2& viewportMin,
            const glm::vec2& viewportSize,
            CameraComponent* camera,
            SceneRenderer& renderer,
            Scene& scene
        );
    };
}
#endif