// -----------------------------------------------------------------------------
// eml_tree.hpp - parser for pure EML expressions (output of eml_compiler_v4.py)
//
// Grammar: EML[a, b] | 1 | x | y | z      (whitespace ignored)
// -----------------------------------------------------------------------------
#pragma once

#include <algorithm>
#include <cctype>
#include <memory>
#include <stdexcept>
#include <string>

namespace emltree {

struct Node {
    char                  kind = '1';   // 'E' (EML), '1', 'x', 'y', 'z'
    std::unique_ptr<Node> l, r;
};

struct Parser {
    const std::string& s;
    size_t             p     = 0;
    size_t             nodes = 0;

    explicit Parser(const std::string& str) : s(str) {}

    void ws() { while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) ++p; }

    void expect(char c) {
        ws();
        if (p >= s.size() || s[p] != c)
            throw std::runtime_error(std::string("parse error: expected '") + c + "' at " + std::to_string(p));
        ++p;
    }

    std::unique_ptr<Node> parse() {
        ws();
        auto n = std::make_unique<Node>();
        if (s.compare(p, 3, "EML") == 0) {
            p += 3;
            expect('[');
            n->kind = 'E';
            n->l    = parse();
            expect(',');
            n->r    = parse();
            expect(']');
            ++nodes;
        } else if (p < s.size() && (s[p] == '1' || s[p] == 'x' || s[p] == 'y' || s[p] == 'z')) {
            n->kind = s[p++];
        } else {
            throw std::runtime_error("parse error at " + std::to_string(p));
        }
        return n;
    }
};

inline int depth(const Node& n) { return n.kind == 'E' ? 1 + std::max(depth(*n.l), depth(*n.r)) : 0; }

// variable index of a leaf ('x' -> 0, 'y' -> 1, 'z' -> 2), -1 for the constant 1
inline int var_index(char kind) { return kind == 'x' ? 0 : kind == 'y' ? 1 : kind == 'z' ? 2 : -1; }

}  // namespace emltree
