/*
 * Copyright (C) 2019 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <matdbg/ShaderExtractor.h>

#include <filaflat/ChunkContainer.h>
#include <filaflat/DictionaryReader.h>
#include <filaflat/MaterialChunk.h>
#include <filaflat/Unflattener.h>

#include <filament/MaterialChunkType.h>
#include <filament/MaterialEnums.h>

#include <backend/DriverEnums.h>

using namespace filament;
using namespace backend;
using namespace filaflat;
using namespace filamat;
using namespace utils;

namespace filament {
namespace matdbg {

ShaderExtractor::ShaderExtractor(backend::ShaderLanguage target, const void* data, size_t size)
        : mChunkContainer(data, size), mMaterialChunk(mChunkContainer) {
    assert_invariant(target != ShaderLanguage::UNSPECIFIED);
    switch (target) {
        case backend::ShaderLanguage::ESSL1:
            mMaterialTag = ChunkType::MaterialEssl1;
            mDictionaryTag = ChunkType::DictionaryText;
            break;
        case backend::ShaderLanguage::ESSL3:
            mMaterialTag = ChunkType::MaterialGlsl;
            mDictionaryTag = ChunkType::DictionaryText;
            break;
        case backend::ShaderLanguage::MSL:
            mMaterialTag = ChunkType::MaterialMetal;
            mDictionaryTag = ChunkType::DictionaryText;
            break;
        case backend::ShaderLanguage::METAL_LIBRARY:
            mMaterialTag = ChunkType::MaterialMetalLibrary;
            mDictionaryTag = ChunkType::DictionaryMetalLibrary;
            break;
        case backend::ShaderLanguage::UNSPECIFIED:
            // that cannot happen
            break;
    }
}

bool ShaderExtractor::parse() noexcept {
    if (mChunkContainer.parse()) {
        return mMaterialChunk.initialize(mMaterialTag);
    }
    return false;
}

bool ShaderExtractor::getDictionary(BlobDictionary& dictionary) noexcept {
    return DictionaryReader::unflatten(mChunkContainer, mDictionaryTag, dictionary);
}

bool ShaderExtractor::getShader(ShaderModel shaderModel,
        Variant variant, ShaderStage stage, ShaderContent& shader) noexcept {

    ChunkContainer const& cc = mChunkContainer;
    if (!cc.hasChunk(mMaterialTag) || !cc.hasChunk(mDictionaryTag)) {
        return false;
    }

    BlobDictionary blobDictionary;
    if (!DictionaryReader::unflatten(cc, mDictionaryTag, blobDictionary)) {
        return false;
    }

    return mMaterialChunk.getShader(shader, blobDictionary, shaderModel, variant, stage);
}

} // namespace matdbg
} // namespace filament
