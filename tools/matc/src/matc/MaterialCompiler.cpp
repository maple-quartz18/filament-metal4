/*
 * Copyright (C) 2017 The Android Open Source Project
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

#include "MaterialCompiler.h"

#include <memory>
#include <iostream>
#include <utility>

#include <filamat/MaterialBuilder.h>

#include <filament-matp/Config.h>

#include <utils/JobSystem.h>
#include <utils/Log.h>
#include <utils/Path.h>


using namespace utils;
using namespace filamat;
using namespace std::placeholders;

namespace matc {

bool MaterialCompiler::run(const matp::Config& config) {
    matp::Config::Input* input = config.getInput();
    ssize_t size = input->open();
    if (size <= 0) {
        std::cerr << "Input file is empty" << std::endl;
        return false;
    }
    std::unique_ptr<const char[]> buffer = input->read();

    utils::Path const materialFilePath = utils::Path(input->getName()).getAbsolutePath();
    assert(materialFilePath.isFile());

    if (config.rawShaderMode()) {
        std::cerr << "Raw GLSL shader compilation was removed; matc accepts .mat materials only."
                  << std::endl;
        return false;
    }
    auto [resolvedStatus, resolvedString] =
            mParser.resolveIncludes(buffer, size, materialFilePath,
            config.getInsertLineDirectives(),
            config.getInsertLineDirectiveChecks());

    // It has failed to resolve the include directives.
    if (!resolvedStatus.isOk()) {
        std::cerr << resolvedStatus.getMessage() << std::endl;
        return false;
    }

    // Now that the buffer is mutated, we need to update the buffer pointer and the size
    // before parsing.
    size = resolvedString.size();
    auto modifiedBuffer = std::make_unique<char[]>(size);
    std::strncpy(modifiedBuffer.get(), resolvedString.c_str(), size);
    buffer = std::move(modifiedBuffer);

    if (config.getOutputFormat() == matp::Config::OutputFormat::MAT) {
        return writeMat(buffer, size, config);
    }

    mParser.processTemplateSubstitutions(config, size, buffer);

    MaterialBuilder::init();
    MaterialBuilder builder;

    utils::Status status = mParser.parse(builder, config, size, buffer);
    if (!status.isOk()) {
        std::cerr << status.getMessage() << std::endl;
        return false;
    }

    if (config.getIncludeSourceMaterial()) {
        builder.materialSource(std::string_view(buffer.get(), size));
    }

    // If we're reflecting parameters, the MaterialParser will have handled it inside of parse().
    // We should return here to avoid actually building a material.
    if (config.getReflectionTarget() != matp::Config::Metadata::NONE) {
        std::cout << status.getMessage() << std::endl;
        return true;
    }

    builder.compilationParameters(config.toPIISafeString().c_str());

    JobSystem js;
    js.adopt();

    // Write builder.build() to output.
    Package const package = builder.build(js);

    js.emancipate();
    MaterialBuilder::shutdown();

    if (!package.isValid()) {
        std::cerr << "Could not compile material " << config.getInput()->getName() << std::endl;
        return false;
    }

    return writePackage(package, config);
}

bool MaterialCompiler::checkParameters(const matp::Config& config) {
    // Check for input file.
    if (config.getInput() == nullptr) {
        std::cerr << "Missing input filename." << std::endl;
        return false;
    }

    // If we have reflection we don't need an output file
    if (config.getReflectionTarget() != matp::Config::Metadata::NONE) {
        return true;
    }

    // Check for output format.
    if (config.getOutput() == nullptr) {
        std::cerr << "Missing output filename." << std::endl;
        return false;
    }

    return true;
}

bool MaterialCompiler::compileRawShader(const char* glsl, size_t size, bool isDebug,
        matp::Config::Output* output, const char* ext) const noexcept {
    (void) glsl;
    (void) size;
    (void) isDebug;
    (void) output;
    (void) ext;
    return false;
}

} // namespace matc
