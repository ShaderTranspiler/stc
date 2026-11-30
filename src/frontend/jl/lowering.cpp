#include "frontend/jl/lowering.hpp"
#include "common/report.hpp"
#include "frontend/jl/ast_utils.hpp"
#include "sir/ast.hpp"
#include "types/type_to_string.hpp"

#include <array>

namespace {

using SIRNodeId = stc::sir::NodeId;
using namespace stc::jl;

[[nodiscard]] STC_FORCE_INLINE bool is_ret_type_allowed(const TypeDescriptor& ret_type) {
    return ret_type.is_scalar() || ret_type.is_vector() || ret_type.is_matrix() ||
           ret_type.is_array() || ret_type.is_struct() ||
           ret_type.is_builtin(BuiltinTypeKind::Nothing);
}

} // namespace

namespace stc::jl {

void JLLoweringVisitor::dump(const Expr& expr, std::ostream& out) {
    NodeId subtree_root = ctx.calculate_node_id(expr);
    ctx.dump(subtree_root, jl_ast_root, sir_ctx.config.error_dump_verbosity, out, sir_ctx.type_pool,
             sir_ctx.sym_pool, sir_ctx.config);
}

SIRNodeId JLLoweringVisitor::fail(std::string_view msg, const Expr& expr) {
    _success = false;

    auto [loc, file] = sir_ctx.src_info_pool.get_loc_and_file(expr.location);
    stc::error(file, loc, msg, sir_ctx.config, [&](std::ostream& out) { dump(expr, out); });

    return SIRNodeId::null_id();
}

SIRNodeId JLLoweringVisitor::internal_error(std::string_view msg, const Expr& expr) {
    // stop user-side failures from propagating into internal errors
    if (!_success)
        return SIRNodeId::null_id();

    _success            = false;
    _had_internal_error = true;

    auto [loc, file] = sir_ctx.src_info_pool.get_loc_and_file(expr.location);
    stc::internal_error(file, loc, msg, sir_ctx.config,
                        [&](std::ostream& out) { dump(expr, out); });

    return SIRNodeId::null_id();
}

bool JLLoweringVisitor::pre_visit_ptr(Expr* expr) {
    swap_lower_type(expr->type);
    return true;
}

SIRNodeId JLLoweringVisitor::visit_default_case() {
    stc::internal_error("null node found in the Julia AST during lowering to SIR");
    this->_success = false;

    return SIRNodeId::null_id();
}

SIRNodeId JLLoweringVisitor::visit_and_check(NodeId id, bool accept_null) {
    Expr* node = ctx.get_node(id);

    SIRNodeId result = visit(id); // use id instead of node to defer nullptr checking

    if (result.is_null()) {
        if (!accept_null && _success) {
            constexpr std::string_view error_msg =
                "null_id returned by a node in the Julia -> SIR lowering visitor.";
            if (node != nullptr)
                internal_error(error_msg, *node);
            else
                stc::internal_error(error_msg);
        }

        return SIRNodeId::null_id();
    }

    return result;
}

SIRNodeId JLLoweringVisitor::visit_ptr(Expr* node) {
    return this->dispatch_wrapper(node);
}

bool JLLoweringVisitor::is_visible_in_current_block(SIRNodeId decl) const {
    auto it = local_decl_block.find(decl);
    // if lowering didn't put it in a block, it's non-local and this check doesn't apply
    if (it == local_decl_block.end())
        return true;

    for (NodeId block : block_stack) {
        if (block == it->second)
            return true;
    }

    return false;
}

SIRNodeId JLLoweringVisitor::lower(NodeId global_cmpd_id) {
    jl_ast_root = global_cmpd_id;

    auto* global_cmpd = ctx.get_and_dyn_cast<CompoundExpr>(global_cmpd_id);
    if (global_cmpd == nullptr) {
        stc::internal_error(
            "null id passed to Julia -> SIR lowering pass as the global scope body");
        return SIRNodeId::null_id();
    }

    auto& body = global_cmpd->body;

    // lift global var decls (including implicit ones) and method decls to the top
    std::vector<NodeId> prepended_exprs{};
    bool encountered_real_body  = false;
    NodeId explicit_main        = NodeId::null_id(); // TODO: error on redecl
    size_t struct_and_iface_cnt = 0;
    for (size_t i = 0; i < body.size();) {
        NodeId expr    = body[i];
        auto ptrdiff_i = static_cast<ptrdiff_t>(i);

        if (ctx.isa<MethodDecl>(expr)) {
            if (sir_ctx.get_sym(ctx.get_and_dyn_cast<MethodDecl>(expr)->identifier) == "main") {
                if (i + 1 != body.size())
                    return fail("if an explicit main function is provided, it has to be the last "
                                "node in the top-level compound expression",
                                *ctx.get_node(expr));

                explicit_main = expr;
            } else {
                prepended_exprs.emplace_back(expr);
            }

            body.erase(body.begin() + ptrdiff_i);
            continue;
        }

        if (ctx.isa<StructDecl>(expr) || ctx.isa<InterfaceBlockDecl>(expr)) {
            prepended_exprs.insert(
                prepended_exprs.begin() + static_cast<ptrdiff_t>(struct_and_iface_cnt), expr);
            body.erase(body.begin() + ptrdiff_i);
            struct_and_iface_cnt++;

            continue;
        }

        if (encountered_real_body) {
            i++;
            continue;
        }

        // CLEANUP: cleanup this loop structure a bit

        if (auto* vdecl = ctx.get_and_dyn_cast<VarDecl>(expr)) {
            if (mst_to_st(vdecl->scope()) == ScopeType::Global) {
                prepended_exprs.emplace_back(expr);

                if (vdecl->initializer.is_null() || !encountered_real_body) {
                    body.erase(body.begin() + ptrdiff_i);
                    continue;
                }

                NodeId dre = ctx.emplace_node<DeclRefExpr>(vdecl->location, expr).first;
                NodeId init_assign =
                    ctx.emplace_node<Assignment>(vdecl->location, dre, vdecl->initializer).first;
                body[i] = init_assign;

                vdecl->initializer = NodeId::null_id();
            }

            i++;
            continue;
        }

        auto* assign = ctx.get_and_dyn_cast<Assignment>(expr);
        if (assign != nullptr && assign->is_implicit_decl()) {
            const auto* dre = ctx.get_and_dyn_cast<DeclRefExpr>(assign->target);
            assert(dre != nullptr);

            auto* vdecl = ctx.get_and_dyn_cast<VarDecl>(dre->decl);
            if (mst_to_st(vdecl->scope()) == ScopeType::Global) {
                body[i] = dre->decl;
                continue; // parse current line again as a global var decl, with initializer
            }

            if (!ctx.isa<MethodDecl>(dre->decl))
                encountered_real_body = true;

            i++;
            continue;
        }

        encountered_real_body = true;
        i++;
    }

    body.insert(body.begin(), prepended_exprs.begin(), prepended_exprs.end());

    if (explicit_main.is_null()) {
        // wrap rest of body in a main function
        size_t body_first_idx = prepended_exprs.size();

        std::vector<NodeId> main_body{};

        if (body_first_idx < body.size()) {
            main_body.reserve(body.size() - body_first_idx);
            main_body.insert(main_body.end(), body.begin() + static_cast<ptrdiff_t>(body_first_idx),
                             body.end());
        }

        body.resize(body_first_idx); // leave one for the main method's decl

        SrcLocationId main_loc = !main_body.empty()
                                     ? ctx.get_node(main_body.back())->location
                                     : (!body.empty() ? ctx.get_node(body.back())->location
                                                      : ctx.src_info_pool.get_location(1, 1));

        NodeId main_cmpd = ctx.emplace_node<CompoundExpr>(main_loc, std::move(main_body)).first;

        explicit_main =
            ctx.emplace_node<MethodDecl>(main_loc, sir_ctx.sym_pool.get_id("main"),
                                         ctx.jl_Nothing_t(), std::vector<NodeId>{}, main_cmpd)
                .first;
    }

    body.emplace_back(explicit_main);

    return visit(global_cmpd);
}

SIRNodeId JLLoweringVisitor::visit_VarDecl(VarDecl& var) {
    if (var.is_silent_decl())
        return SIRNodeId::null_id();

    swap_lower_type(var.annot_type);

    SIRNodeId init =
        !var.initializer.is_null() ? visit_and_check(var.initializer) : SIRNodeId::null_id();

    SIRNodeId lo_decl = emplace_decl<sir::VarDecl>(&var, var.location, var.identifier, var.type,
                                                   var.qualifiers, init);

    if (var.scope() == MaybeScopeType::Local)
        local_decl_block.insert_or_assign(lo_decl, block_stack.back());

    return lo_decl;
}

SIRNodeId JLLoweringVisitor::visit_MethodDecl(MethodDecl& method) {
    if (method_decls_being_lowered.contains(&method))
        return internal_error("method reached its own declaration during lowering", method);

    method_decls_being_lowered.emplace(&method);
    auto prev_block_stack = std::exchange(block_stack, std::vector<NodeId>{NodeId::null_id()});
    block_stack.reserve(EXPECTED_BLOCK_DEPTH);
    ScopeGuard guard{[this, &method, &prev_block_stack]() {
        method_decls_being_lowered.erase(&method);
        block_stack = std::move(prev_block_stack);
    }};

    if (in_method) {
        if (method.has_captured_syms()) {
            return fail(fmt::format("local functions with captured symbols are currently not "
                                    "supported (in definition of function '{}')",
                                    sir_ctx.get_sym(method.identifier)),
                        method);
        }
    }

    bool prev_in_method = in_method;
    in_method           = true;

    if (method.ret_type.is_null() ||
        !is_ret_type_allowed(sir_ctx.type_pool.get_td(method.ret_type))) {
        return fail(fmt::format("cannot lower function with return type '{}'",
                                type_to_string(method.ret_type, sir_ctx, sir_ctx)),
                    method);
    }

    std::vector<SIRNodeId> params;
    params.reserve(method.param_decls.size());

    for (NodeId param : method.param_decls)
        params.push_back(visit_and_check(param));

    SIRNodeId body = visit_and_check(method.body);

    SIRNodeId scoped_body = emplace_node<sir::ScopedStmt>(sir_ctx.get_node(body)->location, body);

    swap_lower_type(method.ret_type);

    in_method = prev_in_method;

    SIRNodeId lo_func = emplace_decl<sir::FunctionDecl>(&method, method.location, method.identifier,
                                                        method.ret_type, std::move(params),
                                                        method.qualifiers, scoped_body);

    // lift local function definitions
    if (in_method) {
        if (global_cmpd_body == nullptr) {
            return internal_error(
                fmt::format("local function found, but global compound's body has not been "
                            "initialized yet (in definition of function '{})",
                            sir_ctx.get_sym(method.identifier)),
                method);
        }

        auto it = global_cmpd_body->begin();
        if (!global_cmpd_body->empty()) {
            it =
                std::find_if(global_cmpd_body->begin(), global_cmpd_body->end(), [&](SIRNodeId id) {
                    if (sir_ctx.isa<sir::StructDecl>(id) ||
                        sir_ctx.isa<sir::InterfaceBlockDecl>(id))
                        return false;

                    auto* fn_decl = sir_ctx.get_and_dyn_cast<sir::FunctionDecl>(id);
                    return fn_decl == nullptr || fn_decl->identifier == sym_main;
                });
        }

        global_cmpd_body->insert(it, lo_func);

        return sir::NodeId::null_id();
    }

    return lo_func;
}

SIRNodeId JLLoweringVisitor::visit_FunctionDecl(FunctionDecl& fn) {
    std::vector<SIRNodeId> methods;
    methods.reserve(fn.methods.size());

    for (NodeId method : fn.methods)
        methods.push_back(visit_and_check(method));

    return emplace_decl<sir::CompoundStmt>(&fn, fn.location, std::move(methods));
}

SIRNodeId JLLoweringVisitor::visit_ParamDecl(ParamDecl& param) {
    if (!param.default_initializer.is_null())
        return fail("default initialized parameters are currently not supported", param);

    swap_lower_type(param.annot_type);

    return emplace_decl<sir::ParamDecl>(&param, param.location, param.identifier, param.type,
                                        param.qualifiers);
}

SIRNodeId JLLoweringVisitor::visit_OpaqueFunction(OpaqueFunction& opaq_fn) {
    return fail(fmt::format("cannot transpile unknown Julia function '{}'",
                            sir_ctx.get_sym(opaq_fn.fn_name())),
                opaq_fn);
}

SIRNodeId JLLoweringVisitor::visit_BuiltinFunction(BuiltinFunction& builtin_fn) {
    return internal_error(
        fmt::format("lowering reached a BuiltinFunction leaf node for '{}'. BuiltinFns should only "
                    "appear as targets to function calls, and should not be separately visited.",
                    sir_ctx.get_sym(builtin_fn.fn_name())),
        builtin_fn);
}

SIRNodeId JLLoweringVisitor::visit_StructDecl(StructDecl& struct_) {
    if (struct_.field_decls.empty()) {
        return fail(fmt::format("empty structs are not allowed (in definition of struct '{}')",
                                sir_ctx.get_sym(struct_.identifier)),
                    struct_);
    }

    if (!struct_.qualifiers.is_null()) {
        return fail(
            fmt::format(
                "qualifiers on struct definitions are not allowed (in definition of struct '{}')",
                sir_ctx.get_sym(struct_.identifier)),
            struct_);
    }

    std::vector<SIRNodeId> fields{};
    fields.reserve(struct_.field_decls.size());

    for (NodeId field : struct_.field_decls)
        fields.push_back(visit_and_check(field));

    return emplace_decl<sir::StructDecl>(&struct_, struct_.location, struct_.identifier,
                                         std::move(fields));
}

SIRNodeId JLLoweringVisitor::visit_InterfaceBlockDecl(InterfaceBlockDecl& iface_blk) {
    if (iface_blk.field_decls.empty())
        return fail(fmt::format("empty interface blocks are not allowed (in definition of '{}')",
                                sir_ctx.get_sym(iface_blk.block_name())),
                    iface_blk);

    std::vector<SIRNodeId> fields{};
    fields.reserve(iface_blk.field_decls.size());

    for (NodeId field : iface_blk.field_decls)
        fields.push_back(visit_and_check(field));

    return emplace_decl<sir::InterfaceBlockDecl>(
        &iface_blk, iface_blk.location, iface_blk.storage_type(), iface_blk.block_name(),
        std::move(fields), iface_blk.instance_name(), iface_blk.qualifiers);
}

SIRNodeId JLLoweringVisitor::visit_FieldDecl(FieldDecl& field) {
    return emplace_decl<sir::FieldDecl>(&field, field.location, field.identifier, field.type,
                                        field.qualifiers);
}

namespace {

[[maybe_unused]] bool can_be_null_in_compound(NodeId node, const JLCtx& ctx) {
    if (node.is_null())
        return false;

    if (ctx.isa<NothingLiteral>(node))
        return true;

    if (ctx.isa<MethodDecl>(node))
        return true;

    const auto* vdecl = ctx.get_and_dyn_cast<VarDecl>(node);
    return vdecl != nullptr && vdecl->is_silent_decl();
}

void add_node_to_compound(std::vector<SIRNodeId>& body, SIRNodeId child, const sir::SIRCtx& ctx) {
    // assumes everything that returns a null id should be omitted
    // for failing cases, _success should already be set by this point, so this is safe
    if (child.is_null())
        return;

    const auto* child_cmpd = ctx.get_and_dyn_cast<sir::CompoundStmt>(child);
    if (child_cmpd != nullptr && child_cmpd->splice()) {
        // inline spliced compounds
        for (SIRNodeId child_elem : child_cmpd->body)
            add_node_to_compound(body, child_elem, ctx);
    } else {
        // nest everything else
        body.push_back(child);
    }
}

} // namespace

SIRNodeId JLLoweringVisitor::visit_CompoundExpr(CompoundExpr& cmpd) {
    // # of local fn defs that will be lifted into the global scope
    static constexpr size_t LOCAL_FN_COUNT_GUESS = 4;

    std::vector<SIRNodeId> lowered_body;
    lowered_body.reserve(cmpd.body.size() + (is_first_cmpd ? LOCAL_FN_COUNT_GUESS : 0));

    bool is_global_cmpd = is_first_cmpd;
    if (is_first_cmpd) {
        global_cmpd_body = &lowered_body;
        is_first_cmpd    = false;
    }

    for (NodeId expr : cmpd.body) {
        SIRNodeId lowered = SIRNodeId::null_id();
        if (auto* expr_as_if = ctx.get_and_dyn_cast<IfExpr>(expr)) {
            // HACK: this basically bypasses the general dispatch logic that everything else follows
            // throughout traversal. fine while it's used here and one other spot, but may need some
            // new design considerations if the number of cases ever grows.
            pre_visit_ptr(expr_as_if);
            lowered = lower_if_stmt(*expr_as_if);
        } else
            lowered = visit_and_check(expr, true);

        // catch unexpected null cases in debug
        assert((!lowered.is_null() || !_success || can_be_null_in_compound(expr, ctx)) &&
               "unexpected node kind lowered to null in a compound expression without failing");

        size_t first_new_elem = lowered_body.size();
        add_node_to_compound(lowered_body, lowered, sir_ctx);

        if (!is_global_cmpd)
            continue;

        // make sure spliced nodes are checked too
        for (size_t i = first_new_elem; i < lowered_body.size(); i++) {
            if (sir_ctx.isa<sir::Decl>(lowered_body[i]))
                continue;

            const auto* expr_node = ctx.get_node(expr);
            assert(expr_node != nullptr);
            return fail("only declarations are allowed at the top level", *expr_node);
        }
    }

    return emplace_node<sir::CompoundStmt>(cmpd.location, std::move(lowered_body));
}

SIRNodeId JLLoweringVisitor::visit_BoolLiteral(BoolLiteral& bool_lit) {
    SIRNodeId id = emplace_node<sir::BoolLiteral>(bool_lit.location, bool_lit.value());
    auto* bl     = sir_ctx.get_and_dyn_cast<sir::BoolLiteral>(id);
    bl->set_type(sir_ctx.type_pool.bool_td());

    return id;
}

#define GEN_INT_LITERAL_VISITOR(type, width, is_signed)                                            \
    /* NOLINTNEXTLINE(bugprone-macro-parentheses) */                                               \
    SIRNodeId JLLoweringVisitor::visit_##type(type& lit) {                                         \
        return emplace_node<sir::IntLiteral>(lit.location,                                         \
                                             sir_ctx.type_pool.int_td((width), (is_signed)),       \
                                             std::to_string(lit.value));                           \
    }

GEN_INT_LITERAL_VISITOR(Int32Literal, 32, true)
GEN_INT_LITERAL_VISITOR(Int64Literal, 64, true)
GEN_INT_LITERAL_VISITOR(UInt8Literal, 8, false)
GEN_INT_LITERAL_VISITOR(UInt16Literal, 16, false)
GEN_INT_LITERAL_VISITOR(UInt32Literal, 32, false)
GEN_INT_LITERAL_VISITOR(UInt64Literal, 64, false)

SIRNodeId JLLoweringVisitor::visit_UInt128Literal(UInt128Literal& lit) {
    return internal_error("unsupported UInt128 literal node not caught by sema", lit);
}

SIRNodeId JLLoweringVisitor::visit_Float32Literal(Float32Literal& lit) {
    return emplace_node<sir::FloatLiteral>(lit.location, sir_ctx.type_pool.float_td(32), lit.value);
}

SIRNodeId JLLoweringVisitor::visit_Float64Literal(Float64Literal& lit) {
    return emplace_node<sir::DoubleLiteral>(lit.location, sir_ctx.type_pool.float_td(64),
                                            lit.value);
}

SIRNodeId JLLoweringVisitor::visit_ArrayLiteral(ArrayLiteral& arr_lit) {
    std::vector<SIRNodeId> lowered_members{};
    lowered_members.reserve(arr_lit.members.size());

    for (NodeId member : arr_lit.members) {
        SIRNodeId lowered_member = visit(member);
        if (lowered_member.is_null()) {
            if (_success)
                return fail("failed to lower member node in ArrayLiteral", arr_lit);

            return SIRNodeId::null_id();
        }

        lowered_members.emplace_back(lowered_member);
    }

    const auto& td = sir_ctx.type_pool.get_td(arr_lit.type);

    if (!td.is_array()) {
        return internal_error(fmt::format("non-array type inferred for array literal node by sema",
                                          type_to_string(arr_lit.type, sir_ctx, sir_ctx)),
                              arr_lit);
    }

    ArrayTD arr_td    = td.as<ArrayTD>();
    const auto& el_td = sir_ctx.type_pool.get_td(arr_td.element_type_id);

    if (el_td.is_array())
        return fail("multidimensional arrays are currently not supported", arr_lit);

    if (!el_td.is_scalar())
        return fail("arrays with non-scalar element types are currently not supported", arr_lit);

    if (arr_td.length != lowered_members.size())
        return internal_error("inferred array length mismatch in type of array literal node",
                              arr_lit);

    return emplace_node<sir::ArrayLiteral>(arr_lit.location, arr_lit.type,
                                           std::move(lowered_members));
}

SIRNodeId JLLoweringVisitor::visit_StringLiteral(StringLiteral& lit) {
    return internal_error("unsupported String literal node not caught by sema", lit);
}

SIRNodeId JLLoweringVisitor::visit_SymbolLiteral(SymbolLiteral& lit) {
    return internal_error("symbol literal in AST should have been resolved by sema", lit);
}

SIRNodeId JLLoweringVisitor::visit_NothingLiteral([[maybe_unused]] NothingLiteral& lit) {
    return SIRNodeId::null_id();
}

SIRNodeId JLLoweringVisitor::visit_OpaqueNode(OpaqueNode& opaq) {
    return internal_error("OpaqueNode node not caught by sema", opaq);
}

SIRNodeId JLLoweringVisitor::visit_GlobalRef(GlobalRef& gref) {
    return fail("GlobalRefs are currently not supported", gref);
}

SIRNodeId JLLoweringVisitor::visit_ImplicitCast(ImplicitCast& impl_cast) {
    return visit_and_check(impl_cast.target);
}

SIRNodeId JLLoweringVisitor::visit_ExplicitCast(ExplicitCast& expl_cast) {
    SIRNodeId inner = visit_and_check(expl_cast.target);
    return emplace_node<sir::ExplicitCast>(expl_cast.location, expl_cast.type, inner);
}

SIRNodeId JLLoweringVisitor::visit_DeclRefExpr(DeclRefExpr& dre) {
    assert(ctx.isa<Decl>(dre.decl));

    Decl* decl        = ctx.get_and_dyn_cast<Decl>(dre.decl);
    SIRNodeId decl_id = SIRNodeId::null_id();

    auto it = decl_map.find(decl);
    if (it != decl_map.end())
        decl_id = it->second;
    else
        decl_id = visit_and_check(dre.decl);

    assert(!decl_id.is_null());

    if (!is_visible_in_current_block(decl_id)) {
        return fail(
            fmt::format("'{}' is declared in a scope that is not accessible from here in the "
                        "target language's semantics (probably a Julia if). Declare it before its "
                        "block as a local.",
                        sir_ctx.get_sym(decl->identifier)),
            dre);
    }

    return emplace_node<sir::DeclRefExpr>(dre.location, decl_id, dre.type);
}

SIRNodeId JLLoweringVisitor::visit_IndexerExpr(IndexerExpr& idx_expr) {
    SIRNodeId lowered_target = visit(idx_expr.target);
    if (lowered_target.is_null())
        return SIRNodeId::null_id();

    auto visit_and_wrap_minus_one = [&](NodeId idx, Expr* idx_node = nullptr) {
        if (idx_node == nullptr)
            idx_node = ctx.get_node(idx);

        assert(idx_node != nullptr);
        assert(sir_ctx.type_pool.is_type_of<IntTD>(idx_node->type));

        SIRNodeId lowered_base = visit(idx);
        if (lowered_base.is_null())
            return SIRNodeId::null_id();

        auto lit_one = emplace_node<sir::IntLiteral>(idx_expr.location, idx_node->type, "1");

        auto wrapped_idx = emplace_node<sir::BinaryOp>(
            idx_expr.location, sir::BinaryOp::OpKind::sub, lowered_base, lit_one);
        return emplace_node<sir::IndexerExpr>(idx_expr.location, lowered_target, wrapped_idx);
    };

    const auto& target_td = sir_ctx.type_pool.get_td(ctx.get_node(idx_expr.target)->type);

    size_t idx_n = idx_expr.indexers.size();
    bool is_arr  = target_td.is_array();
    bool is_vec  = target_td.is_vector();

    if (is_arr || is_vec) {
        if (idx_n != 1)
            return fail("arrays and vectors only support single component indexers", idx_expr);

        NodeId idx     = idx_expr.indexers[0];
        Expr* idx_node = ctx.get_node(idx);
        TypeId idx_t   = idx_node->type;

        if (is_arr) {
            if (!sir_ctx.type_pool.is_type_of<IntTD>(idx_t))
                return fail("non-integer indexer on array is not allowed", idx_expr);

            return visit_and_wrap_minus_one(idx, idx_node);
        }

        if (is_vec) {
            if (sir_ctx.type_pool.is_type_of<IntTD>(idx_t))
                return visit_and_wrap_minus_one(idx, idx_node);

            return fail("non-integer indexer on vector is not allowed", idx_expr);
        }
    }

    return fail(fmt::format("indexers on type '{}' are not allowed",
                            type_to_string(target_td, sir_ctx, sir_ctx)),
                idx_expr);
}

SIRNodeId JLLoweringVisitor::visit_FieldAccess(FieldAccess& acc) {
    Expr* target = ctx.get_node(acc.target);
    assert(target != nullptr);
    const auto& target_td  = sir_ctx.type_pool.get_td(target->type);
    const auto* field_node = ctx.get_and_dyn_cast<SymbolLiteral>(acc.field_decl);
    SymbolId field_sym     = field_node != nullptr ? field_node->value : SymbolId::null_id();

    // CLEANUP: currently swizzles are forced through the field decl
    // either 'field_decl' should be renamed to reflect this or they should have their own type in
    // the Julia AST
    if (target_td.is_vector() && !field_sym.is_null()) {
        assert(field_node != nullptr);

        // swizzle
        std::string_view swizzle = sir_ctx.get_sym(field_sym);
        size_t swizzle_n         = swizzle.length();

        if (swizzle_n == 0 || swizzle_n > 4)
            return internal_error("invalid swizzle component count not caught by sema", acc);

        std::array<uint8_t, 4> comps = {0, 0, 0, 0};
        for (size_t i = 0; i < swizzle_n; i++) {
            comps[i] = parse_swizzle_component(swizzle[i]).first;

            if (comps[i] == INVALID_SWIZZLE)
                return internal_error("invalid swizzle component not caught by sema", acc);
        }

        SIRNodeId lowered_swizzle = emplace_node<sir::SwizzleLiteral>(
            field_node->location, sir_ctx.type_pool.void_td(), static_cast<uint8_t>(swizzle_n),
            comps[0], comps[1], comps[2], comps[3]);

        return emplace_node<sir::IndexerExpr>(acc.location, visit_and_check(acc.target),
                                              lowered_swizzle);
    }

    return emplace_node<sir::FieldAccess>(acc.location, visit_and_check(acc.target),
                                          visit_and_check(acc.field_decl));
}

SIRNodeId JLLoweringVisitor::visit_DotChain(DotChain& dc) {
    if (!dc.is_resolved())
        return internal_error("dot chain expression not resolved by sema", dc);

    return visit_and_check(dc.resolved_expr);
}

SIRNodeId JLLoweringVisitor::visit_Assignment(Assignment& assign) {
    if (assign.is_implicit_decl()) {
        auto* dre = ctx.get_and_dyn_cast<DeclRefExpr>(assign.target);

        assert(dre != nullptr && "assignment marked as an implicit declaration, but lhs is not a "
                                 "declaration reference expression");

        if (!ctx.isa<VarDecl>(dre->decl))
            throw std::logic_error{
                "implicitly declaring assignment initializes a non-variable-declaration node"};

        // should only ever return a VarDecl (or maybe a MethodDecl later on)
        SIRNodeId result = visit_and_check(dre->decl);
        assert(sir_ctx.isa<sir::VarDecl>(result));

        return result;
    }

    return emplace_node<sir::Assignment>(assign.location, visit_and_check(assign.target),
                                         visit_and_check(assign.value));
}

SIRNodeId JLLoweringVisitor::visit_UpdateAssignment(UpdateAssignment& up_assign) {
    using BinOpKind = sir::BinaryOp::OpKind;

    auto* fn_dre = ctx.get_and_dyn_cast<DeclRefExpr>(up_assign.update_fn);
    auto* fn_decl =
        fn_dre != nullptr ? ctx.get_and_dyn_cast<OpaqueFunction>(fn_dre->decl) : nullptr;

    if (fn_decl == nullptr)
        return internal_error("update assignment's operator resolved to a non-opaque function",
                              up_assign);

    SymbolId op_sym = fn_decl->fn_name();

    BinOpKind op{};
    // clang-format off
    if      (op_sym == sym_plus)       op = BinOpKind::add;
    else if (op_sym == sym_minus)      op = BinOpKind::sub;
    else if (op_sym == sym_asterisk)   op = BinOpKind::mul;
    else if (op_sym == sym_slash)      op = BinOpKind::div;
    else if (op_sym == sym_perc)       op = BinOpKind::mod;
    else if (op_sym == sym_dbl_langle) op = BinOpKind::lshift;
    else if (op_sym == sym_dbl_rangle) op = BinOpKind::rshift;
    else if (op_sym == sym_amper)      op = BinOpKind::band;
    else if (op_sym == sym_pipe)       op = BinOpKind::bor;
    else if (op_sym == sym_xor)        op = BinOpKind::bxor;
    // clang-format on
    else
        return fail(
            fmt::format(
                "update assignment's underlying operator cannot be lowered (for operator '{}')",
                sir_ctx.get_sym(op_sym)),
            up_assign);

    if ((op == BinOpKind::lshift || op == BinOpKind::rshift) &&
        sir_ctx.config.warn_strict_conformance) {
        std::string_view op_str = op == BinOpKind::lshift ? "<<=" : ">>=";
        const auto& [loc, file] = sir_ctx.src_info_pool.get_loc_and_file(up_assign.location);
        warning(file, loc,
                fmt::format("STRICT CONFORMANCE: Julia allows update assignment via '{}' to take "
                            "negative values, as well as counts greater or equal to the bit width. "
                            "GLSL leaves these cases undefined.",
                            op_str));
    }

    SIRNodeId lo_target = visit_and_check(up_assign.target);
    SIRNodeId lo_value  = visit_and_check(up_assign.value);

    return emplace_node<sir::UpdateAssignment>(up_assign.location, op, lo_target, lo_value);
}

SIRNodeId JLLoweringVisitor::visit_FunctionCall(FunctionCall& fn_call) {
    using BinOpKind = sir::BinaryOp::OpKind;
    using UnOpKind  = sir::UnaryOp::OpKind;

    auto* target_fn_expr = ctx.get_node(fn_call.target_fn);

    auto* dre = dyn_cast<DeclRefExpr>(target_fn_expr);
    auto* dc  = dyn_cast<DotChain>(target_fn_expr);

    if (dre == nullptr && dc == nullptr)
        return internal_error(
            "non-decl-ref, non-dot-chain node in FunctionCall's target_fn not caught by sema",
            fn_call);

    if (dre != nullptr) {
        if (ctx.isa<SymbolLiteral>(dre->decl))
            return internal_error("unresolved declaration reference expression found post-sema",
                                  *dre);
    }

    if (dc != nullptr) {
        std::string mod_path =
            mod_chain_to_path(dc->chain, ctx, sir_ctx.sym_pool, dc->chain.size() - 1);

        auto& mod_cache = ctx.jl_env.module_cache;

        auto maybe_mod = mod_cache.get_mod(mod_path);
        if (!maybe_mod.has_value())
            return internal_error("dot chain with invalid method path not caught by sema", *dc);

        const auto& mod = maybe_mod->get();

        bool valid_mod = mod.mod_ptr() == mod_cache.base_mod.mod_ptr() ||
                         mod.mod_ptr() == mod_cache.gl_utils_mod.mod_ptr() ||
                         mod.mod_ptr() == mod_cache.main_mod.mod_ptr();
        if (!valid_mod) {
            return fail("cannot lower call to module-resolved function not available from Main, "
                        "Base or GLUtils",
                        fn_call);
        }
    }

    auto* decl_expr = ctx.get_node(dre != nullptr ? dre->decl : dc->resolved_expr);

    auto fn_identifier = SymbolId::null_id();
    bool is_ctor       = false;

    if (auto* decl = dyn_cast<FunctionDecl>(decl_expr)) {
        fn_identifier = decl->identifier;
    } else if (auto* builtin = dyn_cast<BuiltinFunction>(decl_expr)) {
        fn_identifier = builtin->fn_name();
    } else if (auto* s_decl = dyn_cast<StructDecl>(decl_expr)) {
        fn_identifier = s_decl->identifier;
        is_ctor       = true;
    } else if (auto* opaq = dyn_cast<OpaqueFunction>(decl_expr)) {
        fn_identifier = opaq->fn_name();
        is_ctor       = opaq->is_ctor();
    } else {
        return internal_error("unexpected declaration kind referenced in target of a function call",
                              fn_call);
    }

    if (fn_identifier.is_null())
        return internal_error("couldn't determine identifier for the target of a function call",
                              fn_call);

    auto make_unop = [this, &fn_call](UnOpKind kind) {
        return emplace_node<sir::UnaryOp>(fn_call.location, kind, visit_and_check(fn_call.args[0]));
    };

    if (!is_ctor && fn_call.args.size() == 1) {
        if (fn_identifier == sym_plus)
            return make_unop(UnOpKind::plus);
        if (fn_identifier == sym_minus)
            return make_unop(UnOpKind::minus);
        if (fn_identifier == sym_bang)
            return make_unop(UnOpKind::lneg);
        if (fn_identifier == sym_tilde)
            return make_unop(UnOpKind::bneg);
    } else if (!is_ctor && fn_call.args.size() >= 2) {
        auto maybe_op = sym_to_bin_op(fn_identifier, fn_call.type == sir_ctx.type_pool.bool_td());

        // unwraps >= 2 arguments in a left associative manner
        // in glsl, all binary operations are left to right assoc, so this is fine for now
        if (maybe_op.has_value()) {
            BinOpKind op = *maybe_op;

            if ((op == BinOpKind::lshift || op == BinOpKind::rshift) &&
                sir_ctx.config.warn_strict_conformance) {
                std::string_view op_str = op == BinOpKind::lshift ? "<<" : ">>";
                const auto& [loc, file] = sir_ctx.src_info_pool.get_loc_and_file(fn_call.location);
                warning(
                    file, loc,
                    fmt::format(
                        "STRICT CONFORMANCE: Julia allows operator '{}' to take negative counts, "
                        "as well as counts greater or equal to the bit width. GLSL leaves these "
                        "cases undefined.",
                        op_str));
            }

            size_t args_n     = fn_call.args.size();
            SIRNodeId lhs_ite = visit_and_check(fn_call.args[0]);

            for (size_t i = 1; i < args_n; i++) {
                SIRNodeId rhs = visit_and_check(fn_call.args[i]);

                lhs_ite =
                    sir_ctx.emplace_node<sir::BinaryOp>(fn_call.location, op, lhs_ite, rhs).first;
            }

            return lhs_ite;
        }
    }

    std::vector<SIRNodeId> args{};
    args.reserve(fn_call.args.size());

    for (NodeId arg : fn_call.args)
        args.push_back(visit_and_check(arg));

    if (is_ctor)
        return emplace_node<sir::ConstructorCall>(fn_call.location, fn_call.type, std::move(args));

    return emplace_node<sir::FunctionCall>(fn_call.location, fn_identifier, std::move(args));
}

SIRNodeId JLLoweringVisitor::visit_LogicalBinOp(LogicalBinOp& lbo) {
    using BinOpKind = sir::BinaryOp::OpKind;

    SIRNodeId lhs = visit_and_check(lbo.lhs);
    SIRNodeId rhs = visit_and_check(lbo.rhs);

    return lbo.is_land() ? emplace_node<sir::BinaryOp>(lbo.location, BinOpKind::land, lhs, rhs)
                         : emplace_node<sir::BinaryOp>(lbo.location, BinOpKind::lor, lhs, rhs);
}

SIRNodeId JLLoweringVisitor::lower_if_stmt(IfExpr& if_) {
    SIRNodeId lo_cond = visit_and_check(if_.condition);

    // force branches to be compound statements in all cases
    // (unless it doesn't have a false branch in which case we keep that unset)

    auto lower_into_compound = [this](NodeId branch_src) -> std::optional<SIRNodeId> {
        block_stack.push_back(branch_src);
        const ScopeGuard pop_guard{[this]() { block_stack.pop_back(); }};
#ifndef NDEBUG
        const ScopeGuard pop_assert_guard{
            [this, branch_src]() { assert(branch_src == block_stack.back()); }};
#endif

        SIRNodeId lo_branch_base = SIRNodeId::null_id();

        // elseif gets parsed directly into the branch as an IfExpr, no compound involved
        // so it has to be lowered via this function too, so that it doesn't get coalesced to a
        // ternary unconditionally
        if (auto* branch_as_if = ctx.get_and_dyn_cast<IfExpr>(branch_src)) {
            // same dispatch hack as in visit_CompoundExpr
            pre_visit_ptr(branch_as_if);
            lo_branch_base = lower_if_stmt(*branch_as_if);
        } else
            lo_branch_base = visit_and_check(branch_src, true);

        if (sir_ctx.isa<sir::CompoundStmt>(lo_branch_base))
            return lo_branch_base;

        const Expr* src_branch = ctx.get_node(branch_src);
        if (src_branch == nullptr)
            return std::nullopt;

        std::vector<SIRNodeId> cmpd_body{};

        // if it lowered to null (like a nothing statement), we just insert an empty compound
        if (!lo_branch_base.is_null())
            cmpd_body.emplace_back(lo_branch_base);

        return emplace_node<sir::CompoundStmt>(src_branch->location, std::move(cmpd_body));
    };

    auto lo_true = lower_into_compound(if_.true_branch);
    if (!lo_true.has_value())
        return internal_error("invalid true branch node in if expression", if_);
    lo_true = emplace_node<sir::ScopedStmt>(if_.location, *lo_true);

    SIRNodeId lo_false = SIRNodeId::null_id();
    if (!if_.false_branch.is_null()) {
        auto lo_false_cmpd = lower_into_compound(if_.false_branch);
        if (!lo_false_cmpd.has_value())
            return internal_error("invalid false branch node in if expression", if_);

        lo_false = emplace_node<sir::ScopedStmt>(if_.location, *lo_false_cmpd);
    }

    return emplace_node<sir::IfStmt>(if_.location, lo_cond, *lo_true, lo_false);
}

NodeId JLLoweringVisitor::unwrap_value_if_branch(NodeId node) {
    if (node.is_null()) {
        ::stc::internal_error("unwrap_value_if_branch called with null node");
        return NodeId::null_id();
    }

    if (const auto* node_as_cmpd = ctx.get_and_dyn_cast<CompoundExpr>(node)) {
        if (node_as_cmpd->body.size() == 1)
            return unwrap_value_if_branch(node_as_cmpd->body[0]);

        fail(fmt::format("an if expression used as an r-value cannot have a branch {} "
                         "expression in it",
                         node_as_cmpd->body.empty() ? "without a single" : "with more than one"),
             *node_as_cmpd);

        return NodeId::null_id();
    }

    if (ctx.isa<ReturnStmt>(node) || ctx.isa<BreakStmt>(node) || ctx.isa<ContinueStmt>(node)) {
        const auto* node_base = ctx.get_node(node);
        if (node_base != nullptr) {
            fail("cannot use control flow statements inside an if used as a value (i.e. return, "
                 "break or continue)",
                 *node_base);
        } else {
            ::stc::internal_error("invalid node ID in subtree passed to unwrap_value_if_branch");
        }

        return NodeId::null_id();
    }

    return node;
}

// acts strictly as the value form of IfExpr
// IfExpr-s in statements positions are not visited by this, thanks to the cmpd visitor's
// dispatch hijacking hack
SIRNodeId JLLoweringVisitor::visit_IfExpr(IfExpr& if_) {
    if (if_.true_branch.is_null())
        return internal_error("null true branch inside if expression", if_);
    if (if_.false_branch.is_null())
        return fail("an if expression used as an r-value must have both its branches defined", if_);

    NodeId unwrapped_true_value  = unwrap_value_if_branch(if_.true_branch);
    NodeId unwrapped_false_value = unwrap_value_if_branch(if_.false_branch);
    if (unwrapped_true_value.is_null() || unwrapped_false_value.is_null())
        return SIRNodeId::null_id();

    // we expect sema to take care of the type checking part, since it has more robust capabilities
    // for type compatibility resolution than we do here anyway

    SIRNodeId lo_cond  = visit_and_check(if_.condition);
    SIRNodeId lo_true  = visit_and_check(unwrapped_true_value);
    SIRNodeId lo_false = visit_and_check(unwrapped_false_value);
    if (lo_cond.is_null() || lo_true.is_null() || lo_false.is_null())
        return SIRNodeId::null_id();

    return emplace_node<sir::Ternary>(if_.location, lo_cond, lo_true, lo_false, if_.type);
}

SIRNodeId JLLoweringVisitor::visit_WhileExpr(WhileExpr& while_) {
    SIRNodeId lo_cond = visit_and_check(while_.condition);

    // done for consistency, language rules already match here
    NodeId block_id = while_.body;
    block_stack.push_back(block_id);
    const ScopeGuard pop_guard{[this]() { block_stack.pop_back(); }};
#ifndef NDEBUG
    const ScopeGuard pop_assert_guard{
        [this, block_id]() { assert(block_id == block_stack.back()); }};
#endif

    SIRNodeId lo_body =
        emplace_node<sir::ScopedStmt>(while_.location, visit_and_check(while_.body));

    return emplace_node<sir::WhileStmt>(while_.location, lo_cond, lo_body);
}

SIRNodeId JLLoweringVisitor::visit_ReturnStmt(ReturnStmt& return_stmt) {
    if (return_stmt.inner.is_null() || ctx.isa<NothingLiteral>(return_stmt.inner))
        return emplace_node<sir::ReturnStmt>(return_stmt.location);

    Expr* inner = ctx.get_node(return_stmt.inner);
    if (inner != nullptr && inner->type == ctx.jl_Nothing_t()) {
        // in Julia, you can return a Nothing-typed expression from a function returning Nothing
        // in GLSL, you cannot do void f() {}; void g() { return f(); }
        // we lower expression that might be Nothing-typed into executing them first, then returning
        // nothing regularly, which ensures any side effect is not stripped
        // since a return only ever occurs in a compound, we can splice the generated code into it

        SIRNodeId lo_inner;
        if (auto* inner_as_if = dyn_cast<IfExpr>(inner)) {
            pre_visit_ptr(inner_as_if);
            lo_inner = lower_if_stmt(*inner_as_if);
        } else {
            lo_inner = visit_and_check(return_stmt.inner, true);
        }

        // generate empty return
        SIRNodeId lo_ret = emplace_node<sir::ReturnStmt>(return_stmt.location);
        return emplace_node<sir::CompoundStmt>(return_stmt.location, std::vector{lo_inner, lo_ret},
                                               true);
    }

    SIRNodeId lo_inner = visit_and_check(return_stmt.inner);
    return emplace_node<sir::ReturnStmt>(return_stmt.location, lo_inner);
}

SIRNodeId JLLoweringVisitor::visit_ContinueStmt(ContinueStmt& cont_stmt) {
    return emplace_node<sir::ContinueStmt>(cont_stmt.location);
}

SIRNodeId JLLoweringVisitor::visit_BreakStmt(BreakStmt& break_stmt) {
    return emplace_node<sir::BreakStmt>(break_stmt.location);
}

std::optional<sir::BinaryOp::OpKind> JLLoweringVisitor::sym_to_bin_op(SymbolId sym,
                                                                      bool in_logical_ctx) const {
    using BinOpKind = sir::BinaryOp::OpKind;

    if (sym == sym_plus)
        return BinOpKind::add;
    if (sym == sym_minus)
        return BinOpKind::sub;
    if (sym == sym_asterisk)
        return BinOpKind::mul;
    if (sym == sym_div || sym == sym_slash)
        return BinOpKind::div;
    if (sym == sym_caret)
        return BinOpKind::pow;
    if (sym == sym_perc || sym == sym_rem)
        return BinOpKind::mod;

    if (sym == sym_dbl_eq)
        return BinOpKind::eq;
    if (sym == sym_neq)
        return BinOpKind::neq;
    if (sym == sym_lt)
        return BinOpKind::lt;
    if (sym == sym_leq)
        return BinOpKind::leq;
    if (sym == sym_gt)
        return BinOpKind::gt;
    if (sym == sym_geq)
        return BinOpKind::geq;

    if (sym == sym_amper)
        return BinOpKind::band;
    if (sym == sym_pipe)
        return BinOpKind::bor;
    if (sym == sym_dbl_langle) // <<
        return BinOpKind::lshift;
    if (sym == sym_dbl_rangle) // >>
        return BinOpKind::rshift;

    if (sym == sym_xor) {
        if (in_logical_ctx)
            return BinOpKind::lxor;
        return BinOpKind::bxor;
    }

    return std::nullopt;
}

} // namespace stc::jl
