#pragma once

#include "frontend/jl/visitor.hpp"
#include "sir/context.hpp"

#include <algorithm>
#include <ostream>
#include <unordered_map>
#include <unordered_set>

namespace stc::jl {

// ! IMPORTANT !
// the lowering visitor performs a "partial move" upon construction. this means that it moves source
// info, type and symbol pools from the Julia context to a newly created SIR context. this has two
// important implications:
// a) the julia context passed in should no longer be used externally (similarly to a regular move)
// b) inside the visitor code, nodes can be safely looked up from the original Julia context (ctx),
//    but other resources should be looked up from the SIR context (sir_ctx)
//    partial move ensures that non-node ID-s in the Julia AST can be used for lookup into the new
//    SIR context without problem

class JLLoweringVisitor final : public JLVisitor<JLLoweringVisitor, JLCtx, sir::NodeId> {
    static constexpr size_t EXPECTED_BLOCK_DEPTH = 16;

    using SIRNodeId = sir::NodeId;

    std::unordered_map<Decl*, SIRNodeId> decl_map{};

    // keeps track of which methods are currently being lowered
    // this allows us to catch circular references (a method referencing itself inside) without
    // entering an infinite loop
    std::unordered_set<Decl*> method_decls_being_lowered{};

    // inited in first cmpd's visitor (usable in visitors without lifetime issues)
    std::vector<SIRNodeId>* global_cmpd_body;

    // tracks the current body's subscopes
    // used to detect difference between Julia and GLSL scoping rules (GLSL-specific!)
    std::vector<NodeId> block_stack{NodeId::null_id()};
    std::unordered_map<SIRNodeId, NodeId> local_decl_block{};

    // set by to lower()
    NodeId jl_ast_root{};

    bool is_first_cmpd = true;
    bool in_method     = false;

    bool _success            = true;
    bool _had_internal_error = false;

public:
    explicit JLLoweringVisitor(JLCtx&& ctx, sir::NodeId::id_type initial_node_arena_size)
        : JLVisitor{ctx},
          sir_ctx{sir::SIRCtx::move_pools_from(std::move(ctx), initial_node_arena_size)} {
        cache_symbols();
        block_stack.reserve(EXPECTED_BLOCK_DEPTH);
        local_decl_block.reserve(128);
    }

    bool pre_visit_ptr(Expr* expr);
    SIRNodeId visit_default_case();

    // clang-format off
    #define X(type, kind) STC_AST_VISITOR_DECL(SIRNodeId, type)
        #include "frontend/jl/node_defs/all_nodes.def"
    #undef X
    // clang-format on

    SIRNodeId lower(NodeId global_cmpd_id);

    bool success() const { return _success; }
    bool had_internal_error() const { return _had_internal_error; }

    sir::SIRCtx sir_ctx;

private:
    void dump(const Expr& expr, std::ostream& out);
    SIRNodeId fail(std::string_view msg, const Expr& expr);
    SIRNodeId internal_error(std::string_view msg, const Expr& expr);

    SIRNodeId visit_and_check(NodeId id, bool accept_null = false);

    std::optional<sir::BinaryOp::OpKind> sym_to_bin_op(SymbolId sym, bool in_logical_ctx) const;

    template <typename T, typename... Args>
    SIRNodeId emplace_node(Args&&... args) {
        return sir_ctx.template emplace_node<T>(std::forward<Args>(args)...).first;
    }

    template <typename T, typename... Args>
    SIRNodeId emplace_decl(Decl* src_decl, Args&&... args) {
        if (src_decl == nullptr)
            throw std::logic_error{"Source declaration cannot be null"};

        if (!isa<FieldDecl>(src_decl) && decl_map.contains(src_decl))
            throw std::logic_error{fmt::format("Trying to lower declaration for symbol '{}', but "
                                               "it already has a lowered match",
                                               sir_ctx.get_sym(src_decl->identifier))};

        SIRNodeId id = sir_ctx.template emplace_node<T>(std::forward<Args>(args)...).first;
        decl_map.try_emplace(src_decl, id);

        return id;
    }

    TypeId lower_type(TypeId type) {
        if (type == ctx.jl_Nothing_t())
            return sir_ctx.type_pool.void_td();

        return type;
    }

    void swap_lower_type(TypeId& type) { type = lower_type(type); }

    // unified if handling logic to share between lowering statement-level ternaries and proper if
    // statements
    SIRNodeId lower_if_stmt(IfExpr& if_);

    NodeId unwrap_value_if_branch(NodeId node);

    // skips id-lookup roundtrip for nodes that have already been looked up
    SIRNodeId visit_ptr(Expr* node);

    bool is_visible_in_current_block(SIRNodeId decl) const;

    SymbolId sym_plus, sym_minus, sym_asterisk, sym_slash, sym_div, sym_caret, sym_perc, sym_rem,
        sym_dbl_eq, sym_neq, sym_lt, sym_leq, sym_gt, sym_geq, sym_xor, sym_amper, sym_pipe,
        sym_bang, sym_tilde, sym_dbl_langle, sym_dbl_rangle;
    SymbolId sym_main;
    SymbolId sym_x, sym_y, sym_z, sym_w;

    void cache_symbols() {
        sym_plus       = sir_ctx.sym_pool.get_id("+");
        sym_minus      = sir_ctx.sym_pool.get_id("-");
        sym_asterisk   = sir_ctx.sym_pool.get_id("*");
        sym_slash      = sir_ctx.sym_pool.get_id("/");
        sym_div        = sir_ctx.sym_pool.get_id("div");
        sym_caret      = sir_ctx.sym_pool.get_id("^");
        sym_perc       = sir_ctx.sym_pool.get_id("%");
        sym_rem        = sir_ctx.sym_pool.get_id("rem");
        sym_dbl_eq     = sir_ctx.sym_pool.get_id("==");
        sym_neq        = sir_ctx.sym_pool.get_id("!=");
        sym_lt         = sir_ctx.sym_pool.get_id("<");
        sym_leq        = sir_ctx.sym_pool.get_id("<=");
        sym_gt         = sir_ctx.sym_pool.get_id(">");
        sym_geq        = sir_ctx.sym_pool.get_id(">=");
        sym_xor        = sir_ctx.sym_pool.get_id("xor");
        sym_amper      = sir_ctx.sym_pool.get_id("&");
        sym_pipe       = sir_ctx.sym_pool.get_id("|");
        sym_bang       = sir_ctx.sym_pool.get_id("!");
        sym_tilde      = sir_ctx.sym_pool.get_id("~");
        sym_dbl_langle = sir_ctx.sym_pool.get_id("<<");
        sym_dbl_rangle = sir_ctx.sym_pool.get_id(">>");

        sym_main = sir_ctx.sym_pool.get_id("main");

        sym_x = sir_ctx.sym_pool.get_id("x");
        sym_y = sir_ctx.sym_pool.get_id("y");
        sym_z = sir_ctx.sym_pool.get_id("z");
        sym_w = sir_ctx.sym_pool.get_id("w");
    }
};

} // namespace stc::jl
