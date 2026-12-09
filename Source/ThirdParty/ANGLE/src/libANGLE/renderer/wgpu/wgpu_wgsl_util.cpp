//
// Copyright 2024 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//

#include "libANGLE/renderer/wgpu/wgpu_wgsl_util.h"

#include <algorithm>
#include <iostream>
#include <sstream>
#include <string>

#include "common/PackedEnums.h"
#include "common/PackedGLEnums_autogen.h"
#include "common/log_utils.h"
#include "common/utilities.h"
#include "compiler/translator/wgsl/OutputUniformBlocks.h"
#include "libANGLE/Program.h"
#include "libANGLE/ProgramExecutable.h"
#include "libANGLE/renderer/renderer_utils.h"

namespace rx
{
namespace webgpu
{

namespace
{
const bool kOutputReplacements = false;

// GLSL sampler uniforms are extracted from structs. Given a GLSL sampler's associated name string,
// this function retrieves its new WGSL name and strips off array indices.
//
// For extracted samplers, their names are generated and indexed by their order.
std::string GetMappedSamplerName(const std::string &originalName,
                                 angle::HashMap<std::string, size_t> *extractedSamplerIndices)
{
    // Remove array elements
    const std::string samplerName = RemoveArraySubscripts(originalName);

    // Samplers in structs are extracted.
    if (samplerName.find('.') != std::string::npos)
    {
        return GetExtractedStructSamplerName(samplerName, extractedSamplerIndices);
    }

    return samplerName;
}

void ReplaceFoundMarker(const std::string &shaderSource,
                        std::string &newSource,
                        const std::map<std::string, int> &varNameToLocation,
                        const char *marker,
                        const char *markerReplacement,
                        const char *replacementEnd,
                        size_t nextMarker,
                        size_t &currPos)
{
    const char *endOfName = " : ";

    // Copy up to the next marker
    newSource.append(shaderSource, currPos, nextMarker - currPos);

    // Extract name from something like `@location(@@@@@@) NAME : TYPE`.
    size_t startOfNamePos = nextMarker + strlen(marker);
    size_t endOfNamePos   = shaderSource.find(endOfName, startOfNamePos, strlen(endOfName));
    std::string name      = shaderSource.substr(startOfNamePos, endOfNamePos - startOfNamePos);

    // Use the shader variable's name to get the assigned location
    auto locationIter = varNameToLocation.find(name);
    if (locationIter == varNameToLocation.end())
    {
        if (kOutputReplacements)
        {
            std::cout << "Didn't find " << name << ", so skipping to next semicolon" << std::endl;
        }
        // This should be an ignored sampler, so just delete it.
        size_t endOfLine = shaderSource.find(";\n", nextMarker);
        currPos          = endOfLine + 2;
        return;
    }

    // TODO(anglebug.com/42267100): if the GLSL input is a matrix there should be multiple
    // WGSL input variables (multiple vectors representing the columns of the matrix).
    int location = locationIter->second;
    std::ostringstream locationReplacementStream;
    locationReplacementStream << markerReplacement << location << replacementEnd << " " << name;

    if (kOutputReplacements)
    {
        std::cout << "Replace \"" << marker << name << "\" with \""
                  << locationReplacementStream.str() << "\"" << std::endl;
    }

    // Append the new `@location(N) name` and then continue from the ` : type`.
    newSource.append(locationReplacementStream.str());
    currPos = endOfNamePos;
}

// Replaces `@group(3) @binding(@@@@@@-NAME) var<uniform>` of the uniform block NAME with the
// binding of the index of the block in the program.
void ReplaceFoundUniformBlockMarker(const std::string &shaderSource,
                                    std::string &newSource,
                                    const std::map<std::string, int> &blockNameToIndex,
                                    size_t nextMarker,
                                    size_t &currPos)
{
    newSource.append(shaderSource, currPos, nextMarker - currPos);
    size_t startOfNamePos = nextMarker + strlen(sh::kUniformBlockBindingMarker);
    size_t endOfNamePos   = shaderSource.find(')', startOfNamePos);
    std::string name      = shaderSource.substr(startOfNamePos, endOfNamePos - startOfNamePos);
    // The program has the uniform blocks that its shaders use. The others are not used, and their
    // declarations are removed.
    auto indexIter = blockNameToIndex.find(name);
    if (indexIter == blockNameToIndex.end())
    {
        currPos = shaderSource.find(";\n", nextMarker) + 2;
        return;
    }
    const int index = indexIter->second;
    newSource.append("@group(" + std::to_string(sh::kUniformBlockBindGroup) + ") @binding(" +
                     std::to_string(index));
    currPos = endOfNamePos;
}

// Replaces `@@@@@@-sampler-index-ANGLE_texture_NAME` with the index of the GL sampler NAME in the
// samplers of the program, which is the index of its element of the uniform array of the integer
// sampler state.
void ReplaceFoundSamplerIndexMarker(const std::string &shaderSource,
                                    std::string &newSource,
                                    const std::map<std::string, int> &textureNameToSamplerIndex,
                                    size_t nextMarker,
                                    size_t &currPos)
{
    newSource.append(shaderSource, currPos, nextMarker - currPos);
    size_t startOfNamePos = nextMarker + strlen(sh::kSamplerIndexMarker);
    size_t endOfNamePos   = shaderSource.find(';', startOfNamePos);
    std::string name      = shaderSource.substr(startOfNamePos, endOfNamePos - startOfNamePos);
    // The samplers that the program doesn't have are not used, and their textures are removed.
    auto indexIter  = textureNameToSamplerIndex.find(name);
    const int index = indexIter != textureNameToSamplerIndex.end() ? indexIter->second : 0;
    newSource.append(std::to_string(index) + "u");
    currPos = endOfNamePos;
}

std::string WgslReplaceMarkers(const std::string &shaderSource,
                               const std::map<std::string, int> &varNameToLocation,
                               const std::map<std::string, int> &blockNameToIndex,
                               const std::map<std::string, int> &textureNameToSamplerIndex)
{
    const char *locationMarker     = "@location(@@@@@@) ";
    const char *bindingMarker      = "@group(1) @binding(@@@@@@) var ";
    const char *blockMarker        = sh::kUniformBlockBindingMarker;
    const char *samplerIndexMarker = sh::kSamplerIndexMarker;

    std::string newSource;
    newSource.reserve(shaderSource.size());

    // The markers are replaced in the order in which they are in the source. The position of the
    // next marker of each kind is searched for again when the marker before it is replaced.
    size_t currPos                = 0;
    size_t nextLocationMarker     = shaderSource.find(locationMarker);
    size_t nextBindingMarker      = shaderSource.find(bindingMarker);
    size_t nextBlockMarker        = shaderSource.find(blockMarker);
    size_t nextSamplerIndexMarker = shaderSource.find(samplerIndexMarker);
    while (true)
    {
        auto findMarker = [&](const char *marker, size_t *nextMarkerOfKind) {
            if (*nextMarkerOfKind != std::string::npos && *nextMarkerOfKind < currPos)
            {
                *nextMarkerOfKind = shaderSource.find(marker, currPos, strlen(marker));
            }
        };
        findMarker(locationMarker, &nextLocationMarker);
        findMarker(bindingMarker, &nextBindingMarker);
        findMarker(blockMarker, &nextBlockMarker);
        findMarker(samplerIndexMarker, &nextSamplerIndexMarker);
        const size_t nextMarker = std::min(
            {nextLocationMarker, nextBindingMarker, nextBlockMarker, nextSamplerIndexMarker});
        if (nextMarker == std::string::npos)
        {
            // Copy the rest of the shader and end the loop.
            newSource.append(shaderSource, currPos);
            break;
        }
        if (nextMarker == nextLocationMarker)
        {
            ReplaceFoundMarker(shaderSource, newSource, varNameToLocation, locationMarker,
                               "@location(", ")", nextMarker, currPos);
        }
        else if (nextMarker == nextBindingMarker)
        {
            ReplaceFoundMarker(shaderSource, newSource, varNameToLocation, bindingMarker,
                               "@group(1) @binding(", ") var", nextMarker, currPos);
        }
        else if (nextMarker == nextBlockMarker)
        {
            ReplaceFoundUniformBlockMarker(shaderSource, newSource, blockNameToIndex, nextMarker,
                                           currPos);
        }
        else
        {
            ReplaceFoundSamplerIndexMarker(shaderSource, newSource, textureNameToSamplerIndex,
                                           nextMarker, currPos);
        }
    }
    return newSource;
}

void AddShaderVarLocation(std::map<std::string, int> &varNameToLocation,
                          std::string varName,
                          int &startLoc,
                          GLenum varType,
                          unsigned int arraySize)
{
    ASSERT(!gl::IsSamplerType(varType));

    if (!arraySize && !gl::IsMatrixType(varType))
    {
        ASSERT(varNameToLocation.find(varName) == varNameToLocation.end());
        varNameToLocation[varName] = startLoc++;
        return;
    }

    if (arraySize)
    {
        // TODO(anglebug.com/42267100): need to support arrays (of scalars, vectors, and matrices).
        UNIMPLEMENTED();
        return;
    }

    if (gl::IsMatrixType(varType))
    {
        // Split into column vectors.
        for (int i = 0; i < gl::VariableColumnCount(varType); i++)
        {
            std::string fullVarName = varName + "_col" + std::to_string(i);
            ASSERT(varNameToLocation.find(fullVarName) == varNameToLocation.end());
            varNameToLocation[fullVarName] = startLoc++;
        }
    }
}

}  // namespace

template <typename T>
std::string WgslAssignLocationsAndSamplerBindings(const gl::ProgramExecutable &executable,
                                                  const std::string &shaderSource,
                                                  const std::vector<T> shaderVars,
                                                  const gl::ProgramMergedVaryings &mergedVaryings,
                                                  gl::ShaderType shaderType)
{
    std::map<std::string, int> varNameToLocation;
    for (const T &shaderVar : shaderVars)
    {
        if (shaderVar.isBuiltIn())
        {
            continue;
        }
        int loc = shaderVar.getLocation();
        AddShaderVarLocation(varNameToLocation, shaderVar.mappedName, loc, shaderVar.getType(),
                             shaderVar.isArray() ? shaderVar.getBasicTypeElementCount() : 0u);
    }

    int currLocMarker = 0;
    for (const gl::ProgramVaryingRef &linkedVarying : mergedVaryings)
    {
        gl::ShaderBitSet supportedShaderStages =
            gl::ShaderBitSet({gl::ShaderType::Vertex, gl::ShaderType::Fragment});
        ASSERT(linkedVarying.frontShaderStage == gl::ShaderType::InvalidEnum ||
               supportedShaderStages.test(linkedVarying.frontShaderStage));
        ASSERT(linkedVarying.backShaderStage == gl::ShaderType::InvalidEnum ||
               supportedShaderStages.test(linkedVarying.backShaderStage));
        if (!linkedVarying.frontShader && !linkedVarying.backShader)
        {
            continue;
        }
        const sh::ShaderVariable *shaderVar = shaderType == gl::ShaderType::Vertex
                                                  ? linkedVarying.frontShader
                                                  : linkedVarying.backShader;
        if (shaderVar)
        {
            if (shaderVar->isBuiltIn())
            {
                continue;
            }
            AddShaderVarLocation(varNameToLocation, shaderVar->mappedName, currLocMarker,
                                 shaderVar->type,
                                 shaderVar->isArray() ? shaderVar->getBasicTypeElementCount() : 0u);
        }
        else
        {
            const sh::ShaderVariable *otherShaderVar = shaderType == gl::ShaderType::Vertex
                                                           ? linkedVarying.backShader
                                                           : linkedVarying.frontShader;
            if (!otherShaderVar->isBuiltIn())
            {
                // Increment `currLockMarker` to keep locations in sync with the WGSL source
                // generated for the other shader stage, which will also have incremented
                // `currLocMarker` when seeing this variable.
                currLocMarker++;
            }
        }
    }

    const std::vector<gl::SamplerBinding> &samplerBindings = executable.getSamplerBindings();

    // GLSL samplers are split into WGSL samplers/textures and need to be assigned consecutive
    // locations, alternating between a sampler and its corresponding texture.
    // The WGPU backend will read the same metadata and lay out its bind groups in the same
    // alternating fashion.
    //
    // Each element of an array of GLSL samplers has a WGSL sampler and texture of its own, named
    // with the index of the element.
    //
    // The integer samplers have no WGSL sampler, and their binding is not used. The index of each
    // GLSL sampler, or element, is the index of its element of the uniform array of the state of
    // the integer samplers (see sh::kIntegerSamplerParamsVarName).
    angle::HashMap<std::string, size_t> extractedSamplerIndices;
    std::map<std::string, int> textureNameToSamplerIndex;
    int samplerSlot = 0;
    for (uint32_t textureIndex = 0; textureIndex < samplerBindings.size(); ++textureIndex)
    {
        // Get the name of the sampler variable from the uniform metadata.
        uint32_t uniformIndex          = executable.getUniformIndexFromSamplerIndex(textureIndex);
        const std::string &uniformName = executable.getUniformNames()[uniformIndex];
        std::string mappedSamplerName = GetMappedSamplerName(uniformName, &extractedSamplerIndices);
        const bool isArray             = executable.getUniforms()[uniformIndex].isArray();

        for (uint32_t arrayElement = 0;
             arrayElement < samplerBindings[textureIndex].textureUnitsCount; ++arrayElement)
        {
            std::string name = mappedSamplerName;
            if (isArray)
            {
                name += sh::kSamplerArrayElementSeparator + std::to_string(arrayElement);
            }
            varNameToLocation[std::string(sh::kAngleSamplerPrefix) + name] = samplerSlot;
            varNameToLocation[std::string(sh::kAngleTexturePrefix) + name] = samplerSlot + 1;
            textureNameToSamplerIndex[std::string(sh::kAngleTexturePrefix) + name] =
                samplerSlot / 2;
            samplerSlot += 2;
        }
    }

    // The binding of each user uniform block is its index in the program (see
    // ProgramExecutableWgpu::genBindingLayoutIfNecessary()).
    std::map<std::string, int> blockNameToIndex;
    const std::vector<gl::InterfaceBlock> &uniformBlocks = executable.getUniformBlocks();
    for (size_t blockIndex = 0; blockIndex < uniformBlocks.size(); ++blockIndex)
    {
        // The elements of an array of blocks are the blocks <name>[<index>].
        blockNameToIndex[uniformBlocks[blockIndex].nameWithArrayIndex()] =
            static_cast<int>(blockIndex);
    }

    return WgslReplaceMarkers(shaderSource, varNameToLocation, blockNameToIndex,
                              textureNameToSamplerIndex);
}

template std::string WgslAssignLocationsAndSamplerBindings<gl::ProgramInput>(
    const gl::ProgramExecutable &executable,
    const std::string &shaderSource,
    const std::vector<gl::ProgramInput> shaderVars,
    const gl::ProgramMergedVaryings &mergedVaryings,
    gl::ShaderType shaderType);

template std::string WgslAssignLocationsAndSamplerBindings<gl::ProgramOutput>(
    const gl::ProgramExecutable &executable,
    const std::string &shaderSource,
    const std::vector<gl::ProgramOutput> shaderVars,
    const gl::ProgramMergedVaryings &mergedVaryings,
    gl::ShaderType shaderType);

}  // namespace webgpu
}  // namespace rx
