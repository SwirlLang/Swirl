#include "sema/TypeResolver.h"
#include "errors/ErrorManager.h"
#include "parser/Parser.h"


bool sema::TypeResolver::checkTypeCompatibility(
    Type* from,
    Type* to,
    bool report_errors,
    const std::optional<SourceLocation>& loc)
{
    if (!from || !to) return false;
    if (from == to)   return true;
    if (from == &GlobalUniversalType || to == &GlobalUniversalType) {
        return true;
    }

    auto report_error = [this, report_errors, loc](const ErrCode code, ErrorContext ctx) {
        if (!report_errors)
            return;
        if (loc.has_value())
            ctx.location = loc.value();

        reportError(code, std::move(ctx));
    };

    if (from->isIntegral() && to->isFloatingPoint() || to->isFloatingPoint() && from->isIntegral()) {
        report_error(ErrCode::INT_AND_FLOAT_CONV, {.type_1 = from, .type_2 = to});
        return false;
    }

    if (from->isIntegral() && to->isIntegral() || from->isFloatingPoint() && to->isFloatingPoint()) {
        if (from->getBitWidth() > to->getBitWidth()) {
            report_error(ErrCode::NO_NARROWING_CONVERSION, {.type_1 = from, .type_2 = to});
            return false;
        }

        if (from->isUnsigned() != to->isUnsigned()) {
            report_error(ErrCode::NO_SIGNED_UNSIGNED_CONV, {.type_1 = from, .type_2 = to});
            return false;
        } return true;
    }


    if (from->isStructType() && to->isStructType()) {
        if (from != to) {
            report_error(ErrCode::INCOMPATIBLE_TYPES, {.type_1 = from, .type_2 = to});
            return false;
        } return true;
    }


    if (from->isReferenceLikeType() && to->isReferenceLikeType()) {
        if (from->getWrappedType() != to->getWrappedType()) {
            report_error(ErrCode::INCOMPATIBLE_TYPES, {.type_1 = from, .type_2 = to});
            return false;
        }

        if (to->is_mutable && !from->is_mutable) {
            report_error(ErrCode::IMMUTABILITY_VIOLATION, {.type_1 = from, .type_2 = to});
            return false;
        }

        return true;
    }


    if (from->getTypeTag() == Type::SLICE && to->getTypeTag() == Type::SLICE) {
        if (!checkTypeCompatibility(from->getWrappedType(), to->getWrappedType(), report_errors, loc))
            return false;
        return true;
    }


    if (from->isArrayType() && to->isArrayType()) {
        if (from->getAggregateSize() != to->getAggregateSize()) {
            report_error(ErrCode::DISTINCTLY_SIZED_ARR, {.type_1 = from, .type_2 = to});
            return false;
        }

        if (!checkTypeCompatibility(from->getWrappedType(), to->getWrappedType(), false)) {
            report_error(ErrCode::INCOMPATIBLE_TYPES, {.type_1 = from, .type_2 = to});
            return false;
        } return true;
    }

    // relax the rules for enums when monomorphizing, this is a clutch since enums are substituted
    // with integers after compile time evaluation, which precedes monomorphization, triggering the type checker
    // for implicit conversion between enums and integral types is prohibited
    if (IsMonomorphization && (from->isEnumType() || to->isEnumType())) {
        return true;
    }

    if (from->isEnumType() && to->isEnumType() && from == to) {
        return true;
    }

    if (from->getTypeTag() == Type::GENERIC || to->getTypeTag() == Type::GENERIC) {
        return true;
    }

    report_error(ErrCode::INCOMPATIBLE_TYPES, {.type_1 = from, .type_2 = to});
    return false;
}


Type* sema::TypeResolver::unify(Type* type1, Type* type2) {
    // either of them being nullptr implies a semantic violation, it is assumed that this was already reported
    // hence the method simply returns
    if (!type1 || !type2) {
        return nullptr;
    }

    if (type1 == type2) {
        return type1;
    }

    if (type1 == &GlobalUniversalType)
        return type2;
    if (type2 == &GlobalUniversalType)
        return type1;

    // return the greater of the two types, ensuring that both integral types are either all signed or unsigned
    if (type1->isIntegral() && type2->isIntegral()) {
        if (type1->isUnsigned() && !type2->isUnsigned() || !type1->isUnsigned() && type2->isUnsigned()) {
            reportError(ErrCode::NO_SIGNED_UNSIGNED_CONV, {.type_1 = type1, .type_2 = type2});
            return nullptr;
        }

        if (type1->getBitWidth() >= type2->getBitWidth()) {
            return type1;
        } return type2;
    }


    // return the greater of the two types
    if (type1->isFloatingPoint() && type2->isFloatingPoint()) {
        if (type1->getBitWidth() >= type2->getBitWidth()) {
            return type1;
        } return type2;
    }

    if (type1->isArrayType() && type2->isArrayType()) {
        if (type1->getAggregateSize() != type2->getAggregateSize()) {
            reportError(
                ErrCode::DISTINCTLY_SIZED_ARR,
                {.type_1 = type1, .type_2 = type2}
                );
            return nullptr;
        }

        return TypeManager.getArrayType(
            unify(type1->getWrappedType(), type2->getWrappedType()), type1->getAggregateSize());
    }

    if (type1->getTypeTag() == Type::GENERIC || type2->getTypeTag() == Type::GENERIC) {
        return &GlobalTypeGeneric;
    }

    if (type1->isEnumType() && type2->isEnumType() && type1 == type2) {
        return type1;
    }

    reportError(ErrCode::INCOMPATIBLE_TYPES, {.type_1 = type1, .type_2 = type2});
    return nullptr;
}


sema::TypeResolver::TypeInfo sema::TypeResolver::evaluateType(Op* node, const TypeContext& ctx) {
    TypeInfo ret{};

    // 1st operand
    auto analysis_1 = inferType(node->operands.at(0), ctx);
    TypeInfo analysis_2{};

    if (analysis_1.deduced_type == nullptr)
        return {};

    if (node->arity == 1) {
        switch (node->op_type) {
            case Op::ADDRESS_TAKING: {
                // take a reference
                if (ctx.bound_type && ctx.bound_type->getTypeTag() == Type::REFERENCE) {
                    node->is_mutable = ctx.bound_type->is_mutable;
                }

                if (analysis_1.deduced_type->getTypeTag() == Type::REFERENCE) {
                    if (!analysis_1.deduced_type->is_mutable && node->is_mutable) {
                        reportError(ErrCode::IMMUTABILITY_VIOLATION, {});
                    }
                } ret.deduced_type = TypeManager.getReferenceType(analysis_1.deduced_type, node->is_mutable);
                break;
            }

            case Op::DEREFERENCE:
                if (!analysis_1.deduced_type->isPointerType()) {
                    reportError(ErrCode::NOT_DEREFERENCE_ABLE, {
                        .type_1 = analysis_1.deduced_type});
                } else ret.deduced_type = analysis_1.deduced_type->to<PointerType>()->of_type;
                break;

            case Op::BITWISE_NOT:
                if (analysis_1.deduced_type && !analysis_1.deduced_type->isIntegral()) {
                    reportError(ErrCode::ONLY_INTEGRAL_BITWISE, {});
                    return {};
                }
            case Op::ALIGNOF:
            case Op::SIZEOF:
                // substitute the expression with a type equal to the inferred type of the expression
                if (node->operands.at(0)->getNodeType() == ND_EXPR &&
                    node->operands.at(0)->getWrappedNodeOrInstance()->getNodeType() != ND_TYPE)
                    {
                    const auto [deduced_type, _] = inferType(node->operands.at(0), {});
                    node->operands[0] = makeNode<TypeWrapper>(deduced_type);
                    }
                ret.deduced_type = &GlobalTypeI64;
                break;
            default:
                ret = analysis_1;
                break;
        }
    } else {
        // 2nd operand
        analysis_2 =
            node->op_type != Op::CAST_OP         &&
            node->op_type != Op::DOT             &&
            node->op_type != Op::SCOPE_RES       &&
            node->op_type != Op::ASSIGNMENT      ?
            inferType(node->operands.at(1), {.bound_type = analysis_1.deduced_type}) :
            TypeInfo{};

        switch (node->op_type) {
            case Op::DIV: {
                if (analysis_2.deduced_type == nullptr)
                    return {};

                if (analysis_1.deduced_type->isIntegral() && analysis_2.deduced_type->isIntegral()) {
                    ret.deduced_type = unify(analysis_1.deduced_type, analysis_2.deduced_type);
                    break;
                } if (analysis_1.deduced_type->isFloatingPoint() && analysis_2.deduced_type->isFloatingPoint()) {
                    ret.deduced_type = &GlobalTypeF64;
                    break;
                } reportError(ErrCode::INCOMPATIBLE_TYPES, {
                    .type_1 = analysis_1.deduced_type,
                    .type_2 = analysis_2.deduced_type,
                });
                break;
            }

            case Op::MOD: {
                if (analysis_2.deduced_type == nullptr)
                    return {};

                if (analysis_1.deduced_type->isIntegral() && analysis_2.deduced_type->isIntegral()) {
                    ret.deduced_type = unify(analysis_1.deduced_type, analysis_2.deduced_type);
                    break;
                }

                reportError(ErrCode::INCOMPATIBLE_TYPES, {
                    .type_1 = analysis_1.deduced_type,
                    .type_2 = analysis_2.deduced_type,
                });
                break;
            }

            case Op::ASSIGNMENT: {
                ret.deduced_type = &GlobalTypeVoid;

                // if (!analysis_1.deduced_type->is_mutable) {
                //     reportError(ErrCode::CANNOT_ASSIGN_TO_CONST, {});
                // }

                analysis_2 = inferType(node->operands.at(1), {.bound_type = analysis_1.deduced_type});

                checkTypeCompatibility(
                    analysis_2.deduced_type,
                    analysis_1.deduced_type,
                    true, node->operands.at(1)->location);

                ret.deduced_type = unify(analysis_1.deduced_type, analysis_2.deduced_type);
                break;
            }

            case Op::INDEXING_OP: {
                if (analysis_2.deduced_type && !analysis_2.deduced_type->isIntegral()) {
                    reportError(
                        ErrCode::NON_INTEGRAL_INDICES, {
                            .type_1 = analysis_2.deduced_type,
                        });
                    break;
                }

                const auto type_str = TypeManager.lookupType(SymMan.getIdInfoOfAGlobal("str"));
                if (analysis_1.deduced_type == type_str) {
                    ret.deduced_type = &GlobalTypeChar;
                } else {
                    ret.deduced_type = analysis_1.deduced_type->getWrappedType();
                }

                node->common_type = ret.deduced_type;
                break;
            }

            case Op::CAST_OP: {
                inferType(node->operands.at(1), ctx);
                ret.deduced_type = node->operands.at(1)->getSwType();

                // the special case of (T as <Protocol-name>)
                // casting to a protocol is a scope-selector: the casted value's
                // static type must implement the protocol, otherwise there is no
                // impl to select the members from
                if (ret.deduced_type && ret.deduced_type->getTypeTag() == Type::PROTOCOL) {
                    auto* protocol_ty = ret.deduced_type->to<ProtocolConstraint>();

                    if (analysis_1.deduced_type) {
                        if (analysis_1.deduced_type->containsGeneric()) {
                            const auto gen_ty = analysis_1.deduced_type->getWrappedTypeOrInstance()->to<GenericType>();
                            assert(gen_ty);

                            // report an error if the generic parameter isn't constrained by the protocol
                            if (!gen_ty->constraints.contains(protocol_ty)) {
                                reportError(ErrCode::GENERIC_NOT_CONSTRAINED, {
                                    .str_1 = gen_ty->toString(),
                                    .str_2 = protocol_ty->toString(),
                                    .location = node->location
                                }); return {};
                            }
                        }

                        else if (!getProtocolInfo(analysis_1.deduced_type, protocol_ty)) {
                            reportError(ErrCode::PROTOCOL_NOT_IMPLEMENTED, {
                               .str_1 = protocol_ty->toString(),
                               .str_2 = analysis_1.deduced_type->toString(),
                               .location = node->location,
                               });
                            return {};
                        }
                    }
                }

                node->common_type = ret.deduced_type;
                break;
            }

            case Op::SCOPE_RES: {
                const auto cast_node = node->getLHS()->getWrappedNodeOrInstance();
                assert(cast_node->getNodeType() == ND_OP && cast_node->to<Op>()->op_type == Op::CAST_OP);
                assert(analysis_1.deduced_type->getTypeTag() == Type::PROTOCOL);

                const auto implementer_ty = inferType(cast_node->to<Op>()->getLHS(), ctx).deduced_type;
                const auto protocol = analysis_1.deduced_type->to<ProtocolConstraint>();

                if (implementer_ty->containsGeneric()) {
                    break;
                }

                const Namespace* impl_scopes[] = {getProtocolInfo(implementer_ty, protocol)->scope};
                assert(impl_scopes[0] != nullptr);

                const auto matches = SymMan.resolveMember(
                    impl_scopes,
                    node->getRHS()->getWrappedNodeOrInstance()->getIdent()->full_qualification.back().name);

                node->getRHS()->getWrappedNodeOrInstance()->getIdent()->value
                    = !matches.empty() ? matches.at(0).id : nullptr;
                ret = inferType(node->getRHS(), ctx);
                node->common_type = ret.deduced_type;
                break;
            }

            case Op::DOT: {
                DisableErrorCode _(*this, ErrCode::UNDEFINED_IDENTIFIER);

                auto* accessed_id = node->getRHS()->getWrappedNodeOrInstance()->getIdent();
                if (!accessed_id) {
                    reportError(ErrCode::SYNTAX_ERROR, {
                        .msg = "Expected a named expression."});
                    return {};
                }

                const std::string_view accessed_member = accessed_id->full_qualification.front().name;

                // check whether the LHS is an operator (DOT is left-associative)
                if (node->getLHS()->getWrappedNodeOrInstance()->getNodeType() == ND_OP) {
                    // the analysis result's `computed_namespace` field would contain
                    // the referenced namespace, if it doesn't, an attempt is made to retrieve
                    // it via the deduced type's identifier
                    auto analysis_result = inferType(node->getLHS(), ctx);
                    Namespace* computed_namespace = analysis_result.computed_namespace;

                    // `(instance as Protocol).member` is a scope-selector: the member is
                    // resolved against the protocol's specific impl for the instance's
                    // static type. the LHS unwraps through any amount of parentheses
                    auto* lhs_node = node->getLHS()->getWrappedNodeOrInstance();
                    if (lhs_node->getNodeType() == ND_OP &&
                        lhs_node->to<Op>()->op_type == Op::CAST_OP &&
                        analysis_result.deduced_type &&
                        analysis_result.deduced_type->getTypeTag() == Type::PROTOCOL)
                    {
                        auto* protocol_ty = analysis_result.deduced_type->to<ProtocolConstraint>();
                        auto* concrete_type =
                            inferType(lhs_node->to<Op>()->operands.at(0), ctx).deduced_type;
                        if (!concrete_type)
                            return {};

                        const auto impl_info = getProtocolInfo(concrete_type, protocol_ty);
                        if (!impl_info)
                            return {};  // an error was already reported

                        const Namespace* impl_scopes[] = {impl_info->scope};
                        const auto matches = SymMan.resolveMember(impl_scopes, accessed_member);
                        if (matches.empty()) {
                            reportError(ErrCode::NO_SUCH_MEMBER, {
                                .str_1 = accessed_member,
                                .str_2 = protocol_ty->toString(),
                            });
                            return {};
                        }

                        auto* member_id = matches.at(0).id;
                        accessed_id->value = member_id;

                        if (node->getRHS()->getWrappedNodeOrInstance()->getNodeType() == ND_CALL) {
                            const auto analysis_res = inferType(node->getRHS(), {
                                .is_method_call = true,
                                .bound_type = ctx.bound_type,
                                .method_id = member_id,
                            });

                            ret.deduced_type = analysis_res.deduced_type;
                        } else {
                            ret.deduced_type = SymMan.lookupDecl(member_id).swirl_type;
                        }

                        ret.computed_namespace = impl_info->scope;
                        node->common_type = ret.deduced_type;
                        return ret;
                    }

                    if (!computed_namespace && analysis_result.deduced_type) {
                        computed_namespace = SymMan.lookupDecl(analysis_result.deduced_type->getIdent()).scope;
                    }

                    if (computed_namespace) {
                        // resolve the member across the namespace and the type's impl-scopes
                        auto* member_id = resolveMember(
                            computed_namespace,
                            analysis_result.deduced_type,
                            accessed_member);

                        if (!member_id)
                            return {};

                        // now when the ID with the name does exist
                        const auto& member_tab_entry = SymMan.lookupDecl(member_id);
                        accessed_id->value = member_id;
                        ret.computed_namespace = member_tab_entry.scope;
                        ret.deduced_type = member_tab_entry.swirl_type;
                        node->common_type = ret.deduced_type;
                        return ret;
                    }

                    // TODO
                    reportError(ErrCode::NOT_A_NAMESPACE, {});
                    return {};
                }

                // now when the LHS isn't an OP:
                const auto accessed_type = getEvalType(node->getLHS())->getWrappedTypeOrInstance();
                auto lhs_id_info = accessed_type->getIdent();


                // resolve the member across the scope and the type's impl-scopes;
                // types without a decl-scope resolve purely against their protocol-impl scopes
                IdentInfo* member_id;
                if (lhs_id_info != nullptr) {
                    const auto& lhs_tab_entry = SymMan.lookupDecl(lhs_id_info);
                    const Namespace* lhs_scope = lhs_tab_entry.scope;

                    if (!lhs_scope) {
                        reportError(ErrCode::NOT_A_NAMESPACE, {
                            .str_1 = lhs_id_info->toString()});
                        return {};
                    }

                    member_id = resolveMember(lhs_scope, accessed_type, accessed_member);
                } else {
                    member_id = resolveMember(nullptr, accessed_type, accessed_member);
                }

                if (!member_id)
                    return {};

                accessed_id->value = member_id;

                const auto& member_tab_entry = SymMan.lookupDecl(member_id);

                auto deduced_type = member_tab_entry.swirl_type;
                auto computed_namespace = member_tab_entry.scope;

                if (node->getRHS()->getWrappedNodeOrInstance()->getNodeType() == ND_CALL) {
                    const auto analysis_res = inferType(node->getRHS(), {
                        .is_method_call = true,
                        .bound_type = ctx.bound_type,
                        .method_id = member_id,
                    });

                    deduced_type = analysis_res.deduced_type;

                    if (deduced_type && deduced_type->getIdent()) {
                        computed_namespace = SymMan.lookupDecl(deduced_type->getIdent()).scope;
                    }
                }

                ret.deduced_type = deduced_type;
                ret.computed_namespace = computed_namespace;
                node->common_type = ret.deduced_type;
                return ret;
            }


            case Op::EXP:
            case Op::EXP_ASSIGN:
                if (analysis_2.deduced_type && !analysis_2.deduced_type->isIntegral()) {
                    reportError(ErrCode::EXPONENTIAL_RHS_INTEGRAL, {});
                    return {};
                }

                ret.deduced_type = analysis_1.deduced_type;
                break;

            case Op::LOGICAL_AND:
            case Op::LOGICAL_OR:
            case Op::LOGICAL_EQUAL:
            case Op::LOGICAL_NOTEQUAL:
            case Op::LOGICAL_NOT:
            case Op::GREATER_THAN:
            case Op::GREATER_THAN_OR_EQUAL:
            case Op::LESS_THAN:
            case Op::LESS_THAN_OR_EQUAL:
                ret.deduced_type = &GlobalTypeBool;
                break;

            case Op::BITWISE_AND_ASSIGN:
            case Op::BITWISE_OR_ASSIGN:
            case Op::BITWISE_XOR_ASSIGN:
            case Op::BITWISE_LSHIFT_ASSIGN:
            case Op::BITWISE_RSHIFT_ASSIGN:

            case Op::BITWISE_XOR:
            case Op::BITWISE_AND:
            case Op::BITWISE_OR:
            case Op::BITWISE_LSHIFT:
            case Op::BITWISE_RSHIFT:
                if (analysis_1.deduced_type && analysis_2.deduced_type) {
                    if (!analysis_1.deduced_type->isIntegral() || !analysis_2.deduced_type->isIntegral()) {
                        reportError(ErrCode::ONLY_INTEGRAL_BITWISE, {});
                        return {};
                    }
                }

            default: {
                ret.deduced_type = unify(analysis_1.deduced_type, analysis_2.deduced_type);
            }
        }
    }

    if (node->arity == 2 && !node->common_type)
        node->common_type = unify(analysis_1.deduced_type, analysis_2.deduced_type);
    else node->common_type = analysis_1.deduced_type;
    return ret;
}