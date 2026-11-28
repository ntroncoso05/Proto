#include "protopch.hpp"
#ifndef PROTO_PLATFORM_ANDROID

#include "CADTessellator.hpp"
#include "ResourceTypes.hpp"
#include "ServiceLocator.hpp"
#include "Log.hpp"

#include <STEPControl_Reader.hxx>
#include <IGESControl_Reader.hxx>
#include <Interface_Static.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <BRep_Tool.hxx>
#include <Poly_Triangulation.hxx>
#include <TopLoc_Location.hxx>
#include <BRepGProp_Face.hxx>
#include <gp_Pnt.hxx>
#include <gp_Vec.hxx>
#include <gp_Trsf.hxx>
#include <TCollection_AsciiString.hxx>
#include <NCollection_Sequence.hxx>
#include <STEPControl_Writer.hxx>
#include <BRepAdaptor_Curve.hxx>
#include <GCPnts_TangentialDeflection.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopoDS_Edge.hxx>
#include "Entity.hpp"
#include "ComponentTypes.hpp"
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <filesystem>
#include <algorithm>
#include <cctype>

namespace Proto
{
    bool CADTessellator::LoadShapeFromFile(const std::string& filePath, TopoDS_Shape& outShape, float& outUnitScaleToMeters)
    {
        std::filesystem::path p(filePath);
        std::string ext = p.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        outUnitScaleToMeters = 0.001f; // Default CAD unit: millimeters -> meters

        if (ext == ".step" || ext == ".stp") {
            STEPControl_Reader reader;
            IFSelect_ReturnStatus status = reader.ReadFile(filePath.c_str());
            if (status != IFSelect_RetDone) {
                PROTO_CORE_ERROR("[CAD ERROR]: Failed to read STEP file: {}", filePath);
                return false;
            }

            // Detect STEP length unit (MM, M, INCH, FT, CM)
            NCollection_Sequence<TCollection_AsciiString> unitLengthNames, unitAngleNames, unitSolidAngleNames;
            reader.FileUnits(unitLengthNames, unitAngleNames, unitSolidAngleNames);
            if (!unitLengthNames.IsEmpty()) {
                std::string unitStr = unitLengthNames.First().ToCString();
                std::transform(unitStr.begin(), unitStr.end(), unitStr.begin(), ::toupper);
                if (unitStr == "M" || unitStr == "METRE" || unitStr == "METER")          outUnitScaleToMeters = 1.0f;
                else if (unitStr == "CM" || unitStr == "CENTIMETRE")                     outUnitScaleToMeters = 0.01f;
                else if (unitStr == "MM" || unitStr == "MILLIMETRE")                     outUnitScaleToMeters = 0.001f;
                else if (unitStr == "INCH" || unitStr == "IN")                           outUnitScaleToMeters = 0.0254f;
                else if (unitStr == "FT" || unitStr == "FOOT")                           outUnitScaleToMeters = 0.3048f;
            }

            reader.TransferRoots();
            outShape = reader.OneShape();
            return !outShape.IsNull();
        }
        else if (ext == ".iges" || ext == ".igs") {
            IGESControl_Reader reader;
            IFSelect_ReturnStatus status = reader.ReadFile(filePath.c_str());
            if (status != IFSelect_RetDone) {
                PROTO_CORE_ERROR("[CAD ERROR]: Failed to read IGES file: {}", filePath);
                return false;
            }
            reader.TransferRoots();
            outShape = reader.OneShape();
            return !outShape.IsNull();
        }

        return false;
    }

    bool CADTessellator::PopulateModelFromShape(
        Model& targetModel,
        const TopoDS_Shape& shape,
        const CADTessellationOptions& options)
    {
        if (shape.IsNull()) return false;

        // 1. Run OpenCascade incremental B-Rep surface tessellation
        // Scale linear deflection into shape's native units
        double nativeDeflection = std::max(1e-5, options.linearDeflection / std::max(options.unitScaleToMeters, 1e-5f));
        BRepMesh_IncrementalMesh mesher(shape, nativeDeflection, false, options.angularDeflection, true);
        mesher.Perform();

        // 2. Create default CAD PBR material
        auto& resManager = ServiceLocator::Get<ResourceManager>();
        targetModel.textureResourceIds.clear();
        targetModel.textureResourceIds.push_back("default_white");
        resManager.Load<Texture>("default_white");

        targetModel.materials.clear();
        Material cadMat{};
        cadMat.name = "CAD_BRep_Material";
        cadMat.baseColorFactor = options.defaultAlbedo;
        cadMat.metallicFactor = options.defaultMetallic;
        cadMat.roughnessFactor = options.defaultRoughness;
        cadMat.baseColorTextureIndex = 0;
        cadMat.doubleSided = true;
        targetModel.materials.push_back(std::move(cadMat));

        // 3. Create single merged Mesh for all B-Rep faces (optimal for bindless single-draw rendering)
        Mesh* brepMesh = new Mesh(targetModel.GetId() + "_brep_mesh");
        brepMesh->isSubmesh = true;

        auto& vertices = brepMesh->GetRawVertices();
        auto& indices = brepMesh->GetRawIndices();

        uint32_t faceCount = 0;
        for (TopExp_Explorer exp(shape, TopAbs_FACE); exp.More(); exp.Next(), ++faceCount) {
            const TopoDS_Face& face = TopoDS::Face(exp.Current());
            TopLoc_Location loc;
            Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
            if (tri.IsNull() || tri->NbTriangles() == 0) continue;

            gp_Trsf trsf = loc.Transformation();
            bool reversed = (face.Orientation() == TopAbs_REVERSED);
            uint32_t baseVertexOffset = static_cast<uint32_t>(vertices.size());

            // Precompute analytic UV surface normals if UV nodes exist
            BRepGProp_Face propFace(face);

            for (int i = 1; i <= tri->NbNodes(); ++i) {
                gp_Pnt p = tri->Node(i).Transformed(trsf);
                Vertex v{};
                // Convert CAD Z-up / native units -> Engine Y-up meters (or scale directly)
                v.pos = glm::vec3(
                    static_cast<float>(p.X()) * options.unitScaleToMeters,
                    static_cast<float>(p.Y()) * options.unitScaleToMeters,
                    static_cast<float>(p.Z()) * options.unitScaleToMeters
                );
                v.color = glm::vec3(1.0f);

                if (tri->HasUVNodes()) {
                    gp_Pnt2d uv = tri->UVNode(i);
                    v.texCoord = glm::vec2(static_cast<float>(uv.X()), static_cast<float>(uv.Y()));

                    gp_Pnt surfP;
                    gp_Vec surfN;
                    propFace.Normal(uv.X(), uv.Y(), surfP, surfN);
                    if (surfN.SquareMagnitude() > 1e-12) {
                        surfN.Normalize();
                        surfN.Transform(trsf);
                        if (reversed) surfN.Reverse();
                        v.normal = glm::normalize(glm::vec3(
                            static_cast<float>(surfN.X()),
                            static_cast<float>(surfN.Y()),
                            static_cast<float>(surfN.Z())
                        ));
                    }
                    else {
                        v.normal = glm::vec3(0.0f, 1.0f, 0.0f);
                    }
                }
                else {
                    v.texCoord = glm::vec2(0.0f);
                    v.normal = glm::vec3(0.0f, 1.0f, 0.0f);
                }

                vertices.push_back(v);
            }

            for (int t = 1; t <= tri->NbTriangles(); ++t) {
                int n1, n2, n3;
                tri->Triangle(t).Get(n1, n2, n3);
                uint32_t i0 = baseVertexOffset + static_cast<uint32_t>(n1 - 1);
                uint32_t i1 = baseVertexOffset + static_cast<uint32_t>(n2 - 1);
                uint32_t i2 = baseVertexOffset + static_cast<uint32_t>(n3 - 1);

                if (reversed) {
                    std::swap(i1, i2);
                }

                // Fallback geometric triangle normal when surface UVs weren't present
                if (!tri->HasUVNodes()) {
                    glm::vec3 e1 = vertices[i1].pos - vertices[i0].pos;
                    glm::vec3 e2 = vertices[i2].pos - vertices[i0].pos;
                    glm::vec3 fn = glm::cross(e1, e2);
                    if (glm::length(fn) > 1e-7f) {
                        fn = glm::normalize(fn);
                        vertices[i0].normal = fn;
                        vertices[i1].normal = fn;
                        vertices[i2].normal = fn;
                    }
                }

                indices.push_back(i0);
                indices.push_back(i1);
                indices.push_back(i2);
            }
        }

        if (vertices.empty() || indices.empty()) {
            delete brepMesh;
            PROTO_CORE_ERROR("[CAD ERROR]: B-Rep shape produced 0 triangles for '{}'", targetModel.GetId());
            return false;
        }

        if (!brepMesh->doLoad()) {
            delete brepMesh;
            return false;
        }

        struct ResourceAccessor : public Resource { static void Confirm(Resource* r) { r->loaded = true; } };
        ResourceAccessor::Confirm(brepMesh);

        Node* rootNode = new Node();
        rootNode->name = targetModel.GetId() + "_CADRoot";
        rootNode->index = 0;
        rootNode->mesh = brepMesh;
        rootNode->materialIndex = 0;

        targetModel.linearNodes.push_back(rootNode);
        targetModel.nodes.push_back(rootNode);

        //PROTO_CORE_INFO("[CAD LOADED]: '{}' | Faces: {} | Vertices: {} | Triangles: {}",
        //    targetModel.GetId(), faceCount, vertices.size(), indices.size() / 3);
        return true;
    }

    void CADTessellator::ExtractEdgeSegments(
        const TopoDS_Shape& shape,
        float unitScaleToMeters,
        std::vector<glm::vec3>& outLineSegments,
        double angularDeflection,
        double curvatureDeflection)
    {
        outLineSegments.clear();
        if (shape.IsNull()) return;

        double nativeCurvDefl = std::max(1e-5, curvatureDeflection / std::max(unitScaleToMeters, 1e-5f));

        for (TopExp_Explorer exp(shape, TopAbs_EDGE); exp.More(); exp.Next()) {
            const TopoDS_Edge& edge = TopoDS::Edge(exp.Current());
            if (BRep_Tool::Degenerated(edge)) continue;

            BRepAdaptor_Curve curve(edge);
            GCPnts_TangentialDeflection discretizer(curve, angularDeflection, nativeCurvDefl);
            int nbPts = discretizer.NbPoints();
            if (nbPts < 2) continue;

            for (int i = 1; i < nbPts; ++i) {
                gp_Pnt p0 = discretizer.Value(i);
                gp_Pnt p1 = discretizer.Value(i + 1);
                outLineSegments.emplace_back(
                    static_cast<float>(p0.X()) * unitScaleToMeters,
                    static_cast<float>(p0.Y()) * unitScaleToMeters,
                    static_cast<float>(p0.Z()) * unitScaleToMeters
                );
                outLineSegments.emplace_back(
                    static_cast<float>(p1.X()) * unitScaleToMeters,
                    static_cast<float>(p1.Y()) * unitScaleToMeters,
                    static_cast<float>(p1.Z()) * unitScaleToMeters
                );
            }
        }
    }

    void CADTessellator::ComputeMassProperties(
        const TopoDS_Shape& shape,
        float unitScaleToMeters,
        double& outVolumeM3,
        double& outAreaM2)
    {
        outVolumeM3 = 0.0;
        outAreaM2 = 0.0;
        if (shape.IsNull()) return;

        GProp_GProps surfProps;
        BRepGProp::SurfaceProperties(shape, surfProps);
        double s = static_cast<double>(unitScaleToMeters);
        outAreaM2 = surfProps.Mass() * (s * s);

        GProp_GProps volProps;
        BRepGProp::VolumeProperties(shape, volProps);
        outVolumeM3 = std::abs(volProps.Mass()) * (s * s * s);
    }

    bool CADTessellator::ExportShapeToSTEP(const TopoDS_Shape& shape, const std::string& filePath)
    {
        if (shape.IsNull()) return false;

        Interface_Static::SetCVal("write.step.unit", "M");

        STEPControl_Writer writer;
        IFSelect_ReturnStatus status = writer.Transfer(shape, STEPControl_AsIs);
        if (status != IFSelect_RetDone) {
            PROTO_CORE_ERROR("[CAD ERROR]: Failed to transfer B-Rep shape to STEP writer.");
            return false;
        }

        status = writer.Write(filePath.c_str());
        if (status != IFSelect_RetDone) {
            PROTO_CORE_ERROR("[CAD ERROR]: Failed to write STEP file: {}", filePath);
            return false;
        }

        PROTO_CORE_INFO("[CAD EXPORTED]: Saved STEP file -> {}", filePath);
        return true;
    }

    static gp_Trsf GlmMat4ToGpTrsf(const glm::mat4& m)
    {
        gp_Trsf trsf;
        trsf.SetValues(
            m[0][0], m[1][0], m[2][0], m[3][0],
            m[0][1], m[1][1], m[2][1], m[3][1],
            m[0][2], m[1][2], m[2][2], m[3][2]
        );
        return trsf;
    }

    bool CADTessellator::BooleanOperation(Entity* targetEntity, Entity* toolEntity, CADBooleanOp op)
    {
        if (!targetEntity || !toolEntity || targetEntity == toolEntity) return false;

        auto* targetCad = targetEntity->GetComponent<CADComponent>();
        auto* toolCad = toolEntity->GetComponent<CADComponent>();
        auto* targetTrans = targetEntity->GetComponent<TransformComponent>();
        auto* toolTrans = toolEntity->GetComponent<TransformComponent>();
        if (!targetCad || !toolCad || !targetTrans || !toolTrans) return false;
        if (targetCad->Shape.IsNull() || toolCad->Shape.IsNull()) return false;

        // Express tool shape in target's native B-Rep coordinate space
        glm::mat4 targetNativeToWorld = targetTrans->GetWorldTransformMatrix()
            * glm::scale(glm::mat4(1.0f), glm::vec3(targetCad->UnitScaleToMeters));
        glm::mat4 toolNativeToWorld = toolTrans->GetWorldTransformMatrix()
            * glm::scale(glm::mat4(1.0f), glm::vec3(toolCad->UnitScaleToMeters));

        glm::mat4 toolToTargetNative = glm::inverse(targetNativeToWorld) * toolNativeToWorld;
        gp_Trsf relTrsf = GlmMat4ToGpTrsf(toolToTargetNative);

        BRepBuilderAPI_Transform xform(toolCad->Shape, relTrsf, true);
        TopoDS_Shape alignedTool = xform.Shape();

        TopoDS_Shape resultShape;
        if (op == CADBooleanOp::Fuse) {
            BRepAlgoAPI_Fuse fuseOp(targetCad->Shape, alignedTool);
            fuseOp.Build();
            if (!fuseOp.IsDone()) {
                PROTO_CORE_ERROR("[CAD ERROR]: Boolean Fuse failed.");
                return false;
            }
            resultShape = fuseOp.Shape();
        }
        else {
            BRepAlgoAPI_Cut cutOp(targetCad->Shape, alignedTool);
            cutOp.Build();
            if (!cutOp.IsDone()) {
                PROTO_CORE_ERROR("[CAD ERROR]: Boolean Cut failed.");
                return false;
            }
            resultShape = cutOp.Shape();
        }

        if (resultShape.IsNull()) return false;

        targetCad->Shape = resultShape;
        targetCad->RebuildMesh();
        return true;
    }

    bool CADTessellator::FilletAllEdges(Entity* targetEntity, float radiusMeters)
    {
        if (!targetEntity || radiusMeters <= 1e-5f) return false;

        auto* cadComp = targetEntity->GetComponent<CADComponent>();
        if (!cadComp || cadComp->Shape.IsNull()) return false;

        double nativeRadius = static_cast<double>(radiusMeters) / std::max(cadComp->UnitScaleToMeters, 1e-5f);

        BRepFilletAPI_MakeFillet filletMaker(cadComp->Shape);
        int edgeCount = 0;
        for (TopExp_Explorer exp(cadComp->Shape, TopAbs_EDGE); exp.More(); exp.Next()) {
            const TopoDS_Edge& edge = TopoDS::Edge(exp.Current());
            if (!BRep_Tool::Degenerated(edge)) {
                filletMaker.Add(nativeRadius, edge);
                ++edgeCount;
            }
        }

        if (edgeCount == 0) return false;

        filletMaker.Build();
        if (!filletMaker.IsDone() || filletMaker.Shape().IsNull()) {
            PROTO_CORE_ERROR("[CAD ERROR]: Fillet radius {:.4f} m is too large for geometry.", radiusMeters);
            return false;
        }

        cadComp->Shape = filletMaker.Shape();
        cadComp->RebuildMesh();
        return true;
    }
}
#endif