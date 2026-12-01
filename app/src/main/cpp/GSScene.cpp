//
// Created by steven on 11/30/23.
//

#include <fstream>
#include "GSScene.h"

#include <random>
#include "shaders.h"

#include "vulkan/Utils.h"
#include "vulkan/DescriptorSet.h"
#include "vulkan/pipelines/ComputePipeline.h"
#include "spdlog/spdlog.h"
#include "vulkan/Shader.h"

#include "base_utils.h"

enum class PropKind {
    Skip,
    X, Y, Z,
    FDC0, FDC1, FDC2,
    FRest,
    Opacity,
    Scale0, Scale1, Scale2,
    Rot0, Rot1, Rot2, Rot3
};

struct PropDispatch {
    PropKind kind;
    int index; // only used for FRest: the f_rest_N index
};

static std::vector<PropDispatch> buildDispatch(const std::vector<PlyProperty>& props, int& outNRestPerChannel) {
    std::vector<PropDispatch> dispatch;
    int maxRestIndex = -1;

    for (const auto& prop : props) {
        const auto& n = prop.name;
        PropDispatch d{PropKind::Skip, 0};

        if      (n == "x")       d = {PropKind::X, 0};
        else if (n == "y")       d = {PropKind::Y, 0};
        else if (n == "z")       d = {PropKind::Z, 0};
        else if (n == "f_dc_0")  d = {PropKind::FDC0, 0};
        else if (n == "f_dc_1")  d = {PropKind::FDC1, 0};
        else if (n == "f_dc_2")  d = {PropKind::FDC2, 0};
        else if (n == "opacity") d = {PropKind::Opacity, 0};
        else if (n == "scale_0") d = {PropKind::Scale0, 0};
        else if (n == "scale_1") d = {PropKind::Scale1, 0};
        else if (n == "scale_2") d = {PropKind::Scale2, 0};
        else if (n == "rot_0")   d = {PropKind::Rot0, 0};
        else if (n == "rot_1")   d = {PropKind::Rot1, 0};
        else if (n == "rot_2")   d = {PropKind::Rot2, 0};
        else if (n == "rot_3")   d = {PropKind::Rot3, 0};
        else if (n.size() > 7 && n.compare(0, 7, "f_rest_") == 0) {
            int idx = std::stoi(n.substr(7));
            d = {PropKind::FRest, idx};
            maxRestIndex = std::max(maxRestIndex, idx);
        }

        dispatch.push_back(d);
    }

    // f_rest values are stored planar: all-R, then all-G, then all-B
    outNRestPerChannel = (maxRestIndex + 1) / 3;
    return dispatch;
}

void GSScene::printVertex(const GSScene::Vertex &v, bool print_shs) {
    LOGO("position: (%f, %f, %f, %f) \nrotation: (%f, %f, %f, %f) \nscale opacity: (%f, %f, %f, %f)\n",
         v.position[0], v.position[1], v.position[2],
         v.rotation[0], v.rotation[1], v.rotation[2],
         v.scale_opacity[0], v.scale_opacity[1], v.scale_opacity[2]
    );
    if(print_shs) {
        std::stringstream shs_stream;
        for (auto shs: v.shs) {
            shs_stream << shs << " ";
        }
        std::string str = shs_stream.str();
        char * cstr = new char[str.size() + 1]; // Allocate memory
        std::strcpy(cstr, str.c_str());
        LOGO("shs: %s", cstr);
    }
}

static void readVertexInto(std::istringstream* plyFile, GSScene::Vertex* vertex,
                           const std::vector<PropDispatch>& dispatch, int nRestPerChannel) {
    float rawSH[48] = {};
    float rawScale[3] = {};
    float rawOpacity = 0.0f;
    glm::vec4 rawRotation = {1.0f, 0.0f, 0.0f, 0.0f};

    for (const auto& d : dispatch) {
        float val;
        plyFile->read(reinterpret_cast<char*>(&val), sizeof(float));
        switch (d.kind) {
            case PropKind::X:       vertex->position.x = val; break;
            case PropKind::Y:       vertex->position.y = val; break;
            case PropKind::Z:       vertex->position.z = val; break;
            case PropKind::FDC0:    rawSH[0] = val; break;
            case PropKind::FDC1:    rawSH[1] = val; break;
            case PropKind::FDC2:    rawSH[2] = val; break;
            case PropKind::FRest:   rawSH[3 + d.index] = val; break;
            case PropKind::Opacity: rawOpacity = val; break;
            case PropKind::Scale0:  rawScale[0] = val; break;
            case PropKind::Scale1:  rawScale[1] = val; break;
            case PropKind::Scale2:  rawScale[2] = val; break;
            case PropKind::Rot0:    rawRotation[0] = val; break;
            case PropKind::Rot1:    rawRotation[1] = val; break;
            case PropKind::Rot2:    rawRotation[2] = val; break;
            case PropKind::Rot3:    rawRotation[3] = val; break;
            case PropKind::Skip:    break;
        }
    }

    vertex->position.w = 1.0f;
    vertex->scale_opacity = glm::vec4(
            std::exp(rawScale[0]), std::exp(rawScale[1]), std::exp(rawScale[2]),
            1.0f / (1.0f + std::exp(-rawOpacity))
    );
    vertex->rotation = glm::normalize(rawRotation);

    // DC components map directly
    vertex->shs[0] = rawSH[0];
    vertex->shs[1] = rawSH[1];
    vertex->shs[2] = rawSH[2];

    // Rearrange f_rest from planar (all-R, all-G, all-B) to interleaved (RGB per coefficient)
    for (int j = 0; j < nRestPerChannel; j++) {
        vertex->shs[(j + 1) * 3 + 0] = rawSH[3 + j];
        vertex->shs[(j + 1) * 3 + 1] = rawSH[3 + nRestPerChannel + j];
        vertex->shs[(j + 1) * 3 + 2] = rawSH[3 + nRestPerChannel * 2 + j];
    }

    // why is this important?
//    assert(vertexStorage.normal.x == 0.0f);
//    assert(vertexStorage.normal.y == 0.0f);
//    assert(vertexStorage.normal.z == 0.0f);
}

void GSScene::loadSmallScene(const std::shared_ptr<VulkanContext>&context){
    std::istringstream plyFile(assetContent, std::ios::binary);

    loadPlyHeader(plyFile);
    header.numVertices = 2;

    int nRestPerChannel;
    auto dispatch = buildDispatch(header.vertexProperties, nRestPerChannel);

    auto vertexStagingBuffer = Buffer::staging(context, header.numVertices * sizeof(Vertex));
    auto* verteces = static_cast<Vertex *>(vertexStagingBuffer->allocation_info.pMappedData);

    readVertexInto(&plyFile, &verteces[0], dispatch, nRestPerChannel);

    verteces[1] = verteces[0];
    verteces[1].position[0] += 5.0f;

    printVertex(verteces[0], true);
    printVertex(verteces[1], true);

    vertexBuffer = createBuffer(context, header.numVertices * sizeof(Vertex));
    vertexBuffer->uploadFrom(vertexStagingBuffer);

    precomputeCov3D(context);
}


void GSScene::load(const std::shared_ptr<VulkanContext>&context) {
//    auto startTime = std::chrono::high_resolution_clock::now();

    std::istringstream plyFile(assetContent, std::ios::binary);
    loadPlyHeader(plyFile);

    int nRestPerChannel;
    auto dispatch = buildDispatch(header.vertexProperties, nRestPerChannel);

    auto vertexStagingBuffer = Buffer::staging(context, header.numVertices * sizeof(Vertex));
    auto* verteces = static_cast<Vertex *>(vertexStagingBuffer->allocation_info.pMappedData);
    LOGD("num vertexes: %i", header.numVertices);

    glm::dvec3 sum(0.0);
    for (auto i = 0; i < header.numVertices; i++) {
        readVertexInto(&plyFile, &verteces[i], dispatch, nRestPerChannel);
        sum += glm::dvec3(verteces[i].position);
    }

    // Scene extent, used to scale camera movement. RMS distance is robust to a
    // few far-away floaters, unlike the bounding box.
    if (header.numVertices > 0) {
        center = glm::vec3(sum / static_cast<double>(header.numVertices));
        double sq = 0.0;
        for (auto i = 0; i < header.numVertices; i++) {
            glm::dvec3 d = glm::dvec3(verteces[i].position) - glm::dvec3(center);
            sq += glm::dot(d, d);
        }
        radius = static_cast<float>(std::sqrt(sq / static_cast<double>(header.numVertices)));
        if (!(radius > 1e-6f)) radius = 1.0f;
    }
    LOGO("Scene center (%f, %f, %f), radius %f", center.x, center.y, center.z, radius);

    vertexBuffer = createBuffer(context, header.numVertices * sizeof(Vertex));
    vertexBuffer->uploadFrom(vertexStagingBuffer);

    precomputeCov3D(context);
}


void GSScene::loadTestScene(const std::shared_ptr<VulkanContext>&context) {
    int testObects = 1;
    header.numVertices = testObects;
    vertexBuffer = createBuffer(context, testObects * sizeof(Vertex));
    auto vertexStagingBuffer = Buffer::staging(context, testObects * sizeof(Vertex));
    auto* verteces = static_cast<Vertex *>(vertexStagingBuffer->allocation_info.pMappedData);

    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_real_distribution<> posgen(-3.0, 3.0);
    std::uniform_real_distribution<> scalegen(100.0, 5000.0);
    std::uniform_real_distribution<> shsgen(-1.0, 1.0);


    for (auto i = 0; i < testObects; i++) {
        verteces[i].position = glm::vec4(posgen(gen), posgen(gen), posgen(gen), 1.0f);
        // verteces[i].normal = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f);
        verteces[i].scale_opacity = glm::vec4(scalegen(gen), scalegen(gen), scalegen(gen), 0.5f);
        verteces[i].rotation = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        for (auto j = 0; j < 48; j++) {
            verteces[i].shs[j] = shsgen(gen);
        }
    }

    vertexBuffer->uploadFrom(vertexStagingBuffer);

    precomputeCov3D(context);
}

void GSScene::loadPlyHeader(std::istringstream& plyFile) {
    std::string line;
    bool headerEnd = false;
    bool inVertex = false;

    while (std::getline(plyFile, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();

        std::istringstream iss(line);
        std::string token;
        iss >> token;

        if (token == "ply") {
            // PLY format indicator
        }
        else if (token == "format") {
            iss >> header.format;
        }
        else if (token == "element") {
            iss >> token;

            if (token == "vertex") {
                iss >> header.numVertices;
                inVertex = true;
            }
            else if (token == "face") {
                iss >> header.numFaces;
                inVertex = false;
            }
            else {
                inVertex = false;
            }
        }
        else if (token == "property") {
            PlyProperty property;
            iss >> property.type >> property.name;
            if (inVertex) {
                header.vertexProperties.push_back(property);
            } else {
                header.faceProperties.push_back(property);
            }
        }
        else if (token == "end_header") {
            headerEnd = true;
            break;
        }
    }

    if (!headerEnd) {
        throw std::runtime_error("Could not find end of header");
    }
}

std::shared_ptr<Buffer> GSScene::createBuffer(const std::shared_ptr<VulkanContext>&context, size_t i) {
    return std::make_shared<Buffer>(
        context, i, vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
        VMA_MEMORY_USAGE_GPU_ONLY, VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT, false);
}

// After loading verteces from .ply input file
// Calculate the upper triangle of the 3x3 covariance matrix for each Gaussian/vertex
// This matrix captures the scale and rotation of each Gaussian
void GSScene::precomputeCov3D(const std::shared_ptr<VulkanContext>&context) {
    cov3DBuffer = createBuffer(context, header.numVertices * sizeof(float) * 6);

    auto pipeline = std::make_shared<ComputePipeline>(
        context, std::make_shared<Shader>(context, "precomp_cov3d", SPV_PRECOMP_COV3D, SPV_PRECOMP_COV3D_len));

    auto descriptorSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             vertexBuffer);
    descriptorSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             cov3DBuffer);
    descriptorSet->build();

    pipeline->addDescriptorSet(0, descriptorSet);
    pipeline->addPushConstant(vk::ShaderStageFlagBits::eCompute, 0, sizeof(float));
    pipeline->build();

    auto commandBuffer = context->beginOneTimeCommandBuffer();
    pipeline->bind(commandBuffer, 0, 0);
    float scaleFactor = 1.0f;
    commandBuffer->pushConstants(pipeline->pipelineLayout.get(), vk::ShaderStageFlagBits::eCompute, 0,
                                 sizeof(float), &scaleFactor);
    int numGroups = (header.numVertices + 255) / 256;
    commandBuffer->dispatch(numGroups, 1, 1);
    context->endOneTimeCommandBuffer(std::move(commandBuffer), VulkanContext::Queue::COMPUTE);

    spdlog::info("Precomputed Cov3D");
}
