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
    #include <BRepFilletAPI_MakeChamfer.hxx>
    #include <BRepBndLib.hxx>
    #include <Bnd_Box.hxx>
    #include <TopExp.hxx>
    #include <GeomAbs_CurveType.hxx>
    #include "Entity.hpp"
    #include "ComponentTypes.hpp"
    #include <BRepAlgoAPI_Fuse.hxx>
    #include <BRepAlgoAPI_Cut.hxx>
    #include <BRepFilletAPI_MakeFillet.hxx>
    #include <BRepBuilderAPI_Transform.hxx>
    #include <NCollection_DataMap.hxx>
    #include <NCollection_IndexedMap.hxx>
    #include <NCollection_List.hxx>
    #include <TopTools_ShapeMapHasher.hxx>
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
            const CADTessellationOptions& options,
            const std::vector<MaterialOverride>* customMaterials,
            const CADFaceMaterialMap* faceMaterialMap)
        {
            if (shape.IsNull()) return false;

            double nativeDeflection = std::max(1e-5, options.linearDeflection / std::max(options.unitScaleToMeters, 1e-5f));
            BRepMesh_IncrementalMesh mesher(shape, nativeDeflection, false, options.angularDeflection, true);
            mesher.Perform();

            auto& resManager = ServiceLocator::Get<ResourceManager>();
            targetModel.textureResourceIds.clear();
            targetModel.textureResourceIds.push_back("default_white");
            resManager.Load<Texture>("default_white");

            targetModel.materials.clear();
            if (customMaterials && !customMaterials->empty()) {
                for (size_t i = 0; i < customMaterials->size(); ++i) {
                    const auto& src = (*customMaterials)[i];
                    Material cadMat{};
                    cadMat.name = std::format("CAD_Slot_{}", i);
                    cadMat.baseColorFactor = src.BaseColorFactor;
                    cadMat.metallicFactor = src.MetallicFactor;
                    cadMat.roughnessFactor = src.RoughnessFactor;
                    cadMat.clearcoatFactor = src.ClearcoatFactor;
                    cadMat.clearcoatRoughness = src.ClearcoatRoughness;
                    cadMat.iridescenceFactor = src.IridescenceFactor;
                    cadMat.emissiveFactor = src.EmissiveFactor;
                    cadMat.baseColorTextureIndex = 0;
                    cadMat.doubleSided = true;
                    targetModel.materials.push_back(std::move(cadMat));
                }
            }
            else {
                Material cadMat{};
                cadMat.name = "CAD_BRep_Material";
                cadMat.baseColorFactor = options.defaultAlbedo;
                cadMat.metallicFactor = options.defaultMetallic;
                cadMat.roughnessFactor = options.defaultRoughness;
                cadMat.baseColorTextureIndex = 0;
                cadMat.doubleSided = true;
                targetModel.materials.push_back(std::move(cadMat));
            }

            const size_t matCount = targetModel.materials.size();
            std::vector<Mesh*> slotMeshes(matCount, nullptr);
            for (size_t m = 0; m < matCount; ++m) {
                slotMeshes[m] = new Mesh(std::format("{}_brep_slot_{}", targetModel.GetId(), m));
                slotMeshes[m]->isSubmesh = true;
            }

            uint32_t faceCount = 0;
            for (TopExp_Explorer exp(shape, TopAbs_FACE); exp.More(); exp.Next(), ++faceCount) {
                const TopoDS_Face& face = TopoDS::Face(exp.Current());
                TopLoc_Location loc;
                Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
                if (tri.IsNull() || tri->NbTriangles() == 0) continue;

                int slotIdx = 0;
                if (faceMaterialMap && faceMaterialMap->IsBound(face)) {
                    slotIdx = std::clamp(faceMaterialMap->Find(face), 0, static_cast<int>(matCount) - 1);
                }

                auto& vertices = slotMeshes[slotIdx]->GetRawVertices();
                auto& indices = slotMeshes[slotIdx]->GetRawIndices();

                gp_Trsf trsf = loc.Transformation();
                bool reversed = (face.Orientation() == TopAbs_REVERSED);
                uint32_t baseVertexOffset = static_cast<uint32_t>(vertices.size());
                BRepGProp_Face propFace(face);

                for (int i = 1; i <= tri->NbNodes(); ++i) {
                    gp_Pnt p = tri->Node(i).Transformed(trsf);
                    Vertex v{};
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

            struct ResourceAccessor : public Resource { static void Confirm(Resource* r) { r->loaded = true; } };
            uint32_t nodeIdx = 0;
            for (size_t m = 0; m < matCount; ++m) {
                if (slotMeshes[m]->GetRawVertices().empty() || slotMeshes[m]->GetRawIndices().empty()) {
                    delete slotMeshes[m];
                    continue;
                }
                if (!slotMeshes[m]->doLoad()) {
                    delete slotMeshes[m];
                    continue;
                }
                ResourceAccessor::Confirm(slotMeshes[m]);

                Node* slotNode = new Node();
                slotNode->name = std::format("{}_CADSlot_{}", targetModel.GetId(), m);
                slotNode->index = nodeIdx++;
                slotNode->mesh = slotMeshes[m];
                slotNode->materialIndex = static_cast<uint32_t>(m);

                targetModel.linearNodes.push_back(slotNode);
                targetModel.nodes.push_back(slotNode);
            }

            if (targetModel.nodes.empty()) {
                PROTO_CORE_ERROR("[CAD ERROR]: B-Rep shape produced 0 triangles for '{}'", targetModel.GetId());
                return false;
            }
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

        static std::vector<MaterialOverride> ExtractEntityBakedMaterials(Entity* entity, const CADComponent* cadComp)
        {
            std::vector<MaterialOverride> result = cadComp->SlotMaterials;
            if (result.empty()) {
                if (auto* mc = entity->GetComponent<ModelComponent>(); mc && mc->GetModelHandle().IsValid()) {
                    if (Model* mod = mc->GetModelHandle().Get(); mod && !mod->materials.empty()) {
                        for (const auto& m : mod->materials) {
                            MaterialOverride ov{};
                            ov.Enabled = true;
                            ov.BaseColorFactor = m.baseColorFactor;
                            ov.MetallicFactor = m.metallicFactor;
                            ov.RoughnessFactor = m.roughnessFactor;
                            ov.ClearcoatFactor = m.clearcoatFactor;
                            ov.ClearcoatRoughness = m.clearcoatRoughness;
                            ov.IridescenceFactor = m.iridescenceFactor;
                            ov.EmissiveFactor = m.emissiveFactor;
                            result.push_back(ov);
                        }
                    }
                }
            }
            if (result.empty()) {
                MaterialOverride def{};
                def.Enabled = true;
                def.BaseColorFactor = glm::vec4(0.76f, 0.79f, 0.84f, 1.0f);
                def.MetallicFactor = 0.15f;
                def.RoughnessFactor = 0.45f;
                result.push_back(def);
            }

            if (auto* ovComp = entity->GetComponent<MaterialOverrideComponent>()) {
                for (const auto& [idx, ov] : ovComp->Overrides) {
                    if (ov.Enabled && idx < result.size()) {
                        result[idx] = ov;
                    }
                }
            }
            return result;
        }

        static void MapShapeHistoryFaces(
            BRepBuilderAPI_MakeShape& builderOp,
            const TopoDS_Shape& sourceShape,
            const CADFaceMaterialMap& sourceMap,
            int slotOffset,
            int defaultSlot,
            CADFaceMaterialMap& outMap)
        {
            for (TopExp_Explorer exp(sourceShape, TopAbs_FACE); exp.More(); exp.Next()) {
                const TopoDS_Shape& oldFace = exp.Current();
                int slot = sourceMap.IsBound(oldFace) ? (sourceMap.Find(oldFace) + slotOffset) : defaultSlot;

                if (!builderOp.IsDeleted(oldFace)) {
                    outMap.Bind(oldFace, slot);
                }
                for (NCollection_List<TopoDS_Shape>::Iterator it(builderOp.Modified(oldFace)); it.More(); it.Next()) {
                    outMap.Bind(it.Value(), slot);
                }
                for (NCollection_List<TopoDS_Shape>::Iterator it(builderOp.Generated(oldFace)); it.More(); it.Next()) {
                    outMap.Bind(it.Value(), slot);
                }
            }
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

                std::unique_ptr<BRepAlgoAPI_BooleanOperation> boolOp;
                if (op == CADBooleanOp::Fuse) {
                    boolOp = std::make_unique<BRepAlgoAPI_Fuse>(targetCad->Shape, alignedTool);
                }
                else {
                    boolOp = std::make_unique<BRepAlgoAPI_Cut>(targetCad->Shape, alignedTool);
                }

                boolOp->Build();
                if (!boolOp->IsDone() || boolOp->Shape().IsNull()) {
                    PROTO_CORE_ERROR("[CAD ERROR]: Boolean operation failed.");
                    return false;
                }

                TopoDS_Shape resultShape = boolOp->Shape();

                std::vector<MaterialOverride> targetMats = ExtractEntityBakedMaterials(targetEntity, targetCad);
                std::vector<MaterialOverride> toolMats = ExtractEntityBakedMaterials(toolEntity, toolCad);
                int toolSlotOffset = static_cast<int>(targetMats.size());

                for (const auto& tm : toolMats) {
                    targetMats.push_back(tm);
                }

                CADFaceMaterialMap mergedFaceMap;
                MapShapeHistoryFaces(*boolOp, targetCad->Shape, targetCad->FaceMaterialMap, 0, 0, mergedFaceMap);
                MapShapeHistoryFaces(*boolOp, alignedTool, toolCad->FaceMaterialMap, toolSlotOffset, toolSlotOffset, mergedFaceMap);

                targetCad->SlotMaterials = std::move(targetMats);
                targetCad->FaceMaterialMap = std::move(mergedFaceMap);
                if (targetEntity->GetComponent<MaterialOverrideComponent>()) {
                    targetEntity->RemoveComponent<MaterialOverrideComponent>();
                }

                targetCad->Shape = resultShape;
                targetCad->RebuildMesh();
                return true;
        }

        static void CollectFilteredEdges(
            const TopoDS_Shape& shape,
            CADTessellator::CADEdgeFilter filter,
            std::vector<TopoDS_Edge>& outEdges)
        {
            outEdges.clear();
            if (shape.IsNull()) return;

            Bnd_Box bbox;
            BRepBndLib::Add(shape, bbox);
            double xmin = 0.0, ymin = 0.0, zmin = 0.0, xmax = 0.0, ymax = 0.0, zmax = 0.0;
            if (!bbox.IsVoid()) {
                bbox.Get(xmin, ymin, zmin, xmax, ymax, zmax);
            }
            double yTol = std::max(1e-4, (ymax - ymin) * 0.02);

            NCollection_IndexedMap<TopoDS_Shape, TopTools_ShapeMapHasher> edgeMap;
            TopExp::MapShapes(shape, TopAbs_EDGE, edgeMap);

            for (int i = 1; i <= edgeMap.Extent(); ++i) {
                const TopoDS_Edge& edge = TopoDS::Edge(edgeMap(i));
                if (BRep_Tool::Degenerated(edge)) continue;

                if (filter == CADTessellator::CADEdgeFilter::AllEdges) {
                    outEdges.push_back(edge);
                    continue;
                }

                BRepAdaptor_Curve curve(edge);
                double u0 = curve.FirstParameter();
                double u1 = curve.LastParameter();
                gp_Pnt p0 = curve.Value(u0);
                gp_Pnt p1 = curve.Value(u1);
                gp_Pnt pMid = curve.Value(0.5 * (u0 + u1));

                if (filter == CADTessellator::CADEdgeFilter::TopEdges) {
                    if (std::abs(p0.Y() - ymax) <= yTol &&
                        std::abs(p1.Y() - ymax) <= yTol &&
                        std::abs(pMid.Y() - ymax) <= yTol) {
                        outEdges.push_back(edge);
                    }
                }
                else if (filter == CADTessellator::CADEdgeFilter::VerticalEdges) {
                    double dy = std::abs(p1.Y() - p0.Y());
                    double dxz = std::hypot(p1.X() - p0.X(), p1.Z() - p0.Z());
                    if (curve.GetType() == GeomAbs_Line && dy > 1e-4 && dxz <= 1e-4) {
                        outEdges.push_back(edge);
                    }
                }
            }
        }

        bool CADTessellator::FilletEdges(Entity* targetEntity, float radiusMeters, CADEdgeFilter filter)
        {
            if (!targetEntity || radiusMeters <= 1e-5f) return false;

            auto* cadComp = targetEntity->GetComponent<CADComponent>();
            if (!cadComp || cadComp->Shape.IsNull()) return false;

            std::vector<TopoDS_Edge> targetEdges;
            CollectFilteredEdges(cadComp->Shape, filter, targetEdges);
            if (targetEdges.empty()) {
                PROTO_CORE_WARN("[CAD WARN]: No matching edges found for fillet filter.");
                return false;
            }

            double nativeRadius = static_cast<double>(radiusMeters) / std::max(cadComp->UnitScaleToMeters, 1e-5f);
            BRepFilletAPI_MakeFillet filletMaker(cadComp->Shape);
            for (const auto& edge : targetEdges) {
                filletMaker.Add(nativeRadius, edge);
            }

            filletMaker.Build();
            if (!filletMaker.IsDone() || filletMaker.Shape().IsNull()) {
                PROTO_CORE_ERROR("[CAD ERROR]: Fillet radius {:.4f} m is too large for selected edges.", radiusMeters);
                return false;
            }

            CADFaceMaterialMap updatedMap;
            MapShapeHistoryFaces(filletMaker, cadComp->Shape, cadComp->FaceMaterialMap, 0, 0, updatedMap);
            cadComp->FaceMaterialMap = std::move(updatedMap);

            cadComp->Shape = filletMaker.Shape();
            cadComp->RebuildMesh();
            return true;
        }

        bool CADTessellator::ChamferEdges(Entity* targetEntity, float distanceMeters, CADEdgeFilter filter)
        {
            if (!targetEntity || distanceMeters <= 1e-5f) return false;

            auto* cadComp = targetEntity->GetComponent<CADComponent>();
            if (!cadComp || cadComp->Shape.IsNull()) return false;

            std::vector<TopoDS_Edge> targetEdges;
            CollectFilteredEdges(cadComp->Shape, filter, targetEdges);
            if (targetEdges.empty()) {
                PROTO_CORE_WARN("[CAD WARN]: No matching edges found for chamfer filter.");
                return false;
            }

            double nativeDist = static_cast<double>(distanceMeters) / std::max(cadComp->UnitScaleToMeters, 1e-5f);
            BRepFilletAPI_MakeChamfer chamferMaker(cadComp->Shape);
            for (const auto& edge : targetEdges) {
                chamferMaker.Add(nativeDist, edge);
            }

            chamferMaker.Build();
            if (!chamferMaker.IsDone() || chamferMaker.Shape().IsNull()) {
                PROTO_CORE_ERROR("[CAD ERROR]: Chamfer distance {:.4f} m is too large for selected edges.", distanceMeters);
                return false;
            }

            CADFaceMaterialMap updatedMap;
            MapShapeHistoryFaces(chamferMaker, cadComp->Shape, cadComp->FaceMaterialMap, 0, 0, updatedMap);
            cadComp->FaceMaterialMap = std::move(updatedMap);

            cadComp->Shape = chamferMaker.Shape();
            cadComp->RebuildMesh();
            return true;
        }
    }
#endif