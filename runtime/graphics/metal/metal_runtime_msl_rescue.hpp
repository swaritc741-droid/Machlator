#pragma once

// The functions of a Metal source this compiler refuses (ray tracing, for one), read from their
// declarations alone. Metal compiled that source, so the program has no way for a library that is none: Godot makes its
// pipelines from it and ends when one of them is bound. With the names there is a library, and its functions become stubs
// when they are asked for, as a function of a .metallib that cannot be translated does. No Vulkan here, so
// tests/test_metal_logic runs it on a PC.

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "msl_lexer.hpp"
#include "msl_preprocess.hpp"
#include "msl_to_air.hpp"

namespace machlator::gfx::metal::msl {

// The name of the function declared from `i` on: the last word before its parameters, attributes and the arguments of
// templates aside. "" when something else is declared there.
inline std::string_view declared_name(const std::vector<Token>& t, size_t i) {
    std::string_view name;
    int brackets = 0, angles = 0;
    for (; i < t.size(); ++i) {
        const std::string_view s = t[i].text;
        if (s == "[") ++brackets;
        else if (s == "]") brackets = std::max(0, brackets - 1);  // [[kernel]] starts inside of them
        if (brackets > 0 || s == "]") continue;
        if (s == "<") ++angles;
        else if (s == ">") --angles;
        else if (s == ">>") angles -= 2;
        else if (angles > 0) continue;
        else if (s == "(") return name;
        else if (t[i].kind == Token::Ident) name = s;
        else if (s != "::" && s != "*" && s != "&") return {};
    }
    return {};
}

// Of the text between the functions only: `vertex` and `object` are names of variables and parameters too.
inline std::vector<MslEntryPoint> declared_entries(const std::vector<Token>& t) {
    static constexpr std::pair<std::string_view, ShaderStage> kStages[] = {{"vertex", ShaderStage::Vertex},
                                                                         {"fragment", ShaderStage::Fragment},
                                                                         {"kernel", ShaderStage::Compute},
                                                                         {"mesh", ShaderStage::Mesh},
                                                                         {"object", ShaderStage::Object}};
    std::vector<MslEntryPoint> out;
    std::vector<bool> braces;  // the open ones: whether it is a body (true) or a namespace
    int bodies = 0, parens = 0;
    bool of_namespace = false;
    for (size_t i = 0; i < t.size(); ++i) {
        const std::string_view s = t[i].text;
        if (s == "namespace") {
            of_namespace = true;
        } else if (s == ";") {
            of_namespace = false;
        } else if (s == "{") {
            braces.push_back(!of_namespace);
            bodies += of_namespace ? 0 : 1;
            of_namespace = false;
        } else if (s == "}") {
            if (braces.empty()) continue;
            bodies -= braces.back() ? 1 : 0;
            braces.pop_back();
        } else if (s == "(") {
            ++parens;
        } else if (s == ")") {
            parens = std::max(0, parens - 1);
        }
        if (bodies > 0 || parens > 0 || t[i].kind != Token::Ident) continue;
        for (const auto& [word, stage] : kStages) {
            if (s != word) continue;
            const std::string name(declared_name(t, i + 1));
            const bool seen = std::any_of(out.begin(), out.end(), [&](const MslEntryPoint& e) { return e.name == name; });
            if (!name.empty() && !seen) out.push_back({name, stage});
        }
    }
    return out;
}

// `defines`: the program's (MslOptions). A source the preprocessor or the lexer refuses has none.
inline std::vector<MslEntryPoint> declared_entries(const std::string& source,
                                                   const std::vector<std::pair<std::string, std::string>>& defines) {
    std::vector<std::pair<std::string, std::string>> all = {  // as msl_to_air.cpp's parse_source has them
        {"__METAL_VERSION__", "230"}, {"__HAVE_FMA__", "1"}, {"__METAL_MACOS__", "1"}};
    all.insert(all.end(), defines.begin(), defines.end());
    std::string text, err;
    std::vector<Token> tokens;
    if (!preprocess(source, all, text, err) || !tokenize(text, tokens, err)) return {};
    return declared_entries(tokens);
}

}  // namespace machlator::gfx::metal::msl
