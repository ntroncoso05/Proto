#pragma once

#ifndef PROTO_PLATFORM_ANDROID
#include <TopoDS_Shape.hxx>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <vector>

namespace Proto
{
    class Model;
    class Entity;

    struct CADTessellationOptions {
        double linearDeflection = 0.002; // Chord tolerance in meters (2 mm default)
        double angularDeflection = 0.35;  // Angular tolerance in radians (~20 deg)
        float  unitScaleToMeters = 0.001f; // STEP/IGES files typically store millimeters -> 0.001 m
        glm::vec4 defaultAlbedo = glm::vec4(0.76f, 0.79f, 0.84f, 1.0f); // Brushed CAD aluminum
        float     defaultMetallic = 0.15f;
        float     defaultRoughness = 0.45f;
    };

    class CADTessellator {
    public:
        // Loads a .step / .stp / .iges / .igs file into a TopoDS_Shape and auto-detects file units -> meters
        static bool LoadShapeFromFile(const std::string& filePath, TopoDS_Shape& outShape, float& outUnitScaleToMeters);

        // Tessellates any OCCT TopoDS_Shape (imported STEP/IGES or procedural sketch extrusion) into a Proto::Model
        static bool PopulateModelFromShape(
            Model& targetModel,
            const TopoDS_Shape& shape,
            const CADTessellationOptions& options = {}
        );

        // Extracts B-Rep sharp edge polyline segments (pairs of endpoints in meters)
        static void ExtractEdgeSegments(
            const TopoDS_Shape& shape,
            float unitScaleToMeters,
            std::vector<glm::vec3>& outLineSegments,
            double angularDeflection = 0.25,
            double curvatureDeflection = 0.002
        );

        // Computes exact B-Rep surface area (m^2) and volume (m^3)
        static void ComputeMassProperties(
            const TopoDS_Shape& shape,
            float unitScaleToMeters,
            double& outVolumeM3,
            double& outAreaM2
        );

        // Exports a TopoDS_Shape to a standard ISO 10303-21 .step file
        static bool ExportShapeToSTEP(const TopoDS_Shape& shape, const std::string& filePath);

        enum class CADBooleanOp {
            Fuse = 0, // Union (A + B)
            Cut = 1  // Subtract tool B from target A (A - B)
        };

        // Performs a 3D Boolean Fuse or Cut between two CAD entities in world space
        static bool BooleanOperation(
            Entity* targetEntity,
            Entity* toolEntity,
            CADBooleanOp op
        );

        // Rounds all sharp edges of a CAD entity by radiusMeters
        static bool FilletAllEdges(
            Entity* targetEntity,
            float radiusMeters
        );
    };
}
#endif