// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "shader_translator/ir/abstract_syntax_list.h"
#include "shader_translator/ir/basic_block.h"

namespace Shader::IR {

BlockList PostOrder(Block* const first_block);

} // namespace Shader::IR
