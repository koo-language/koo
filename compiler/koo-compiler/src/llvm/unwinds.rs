//! Which functions may unwind (docs/proposals/concurrency.md, 4.3 step 1).
//!
//! A function *may unwind* when it contains a loop, can be reached recursively, makes an
//! indirect call, calls something of the support library that waits
//! (`intrinsics::waits`), or calls a function that may unwind. A call of such a function is an `invoke`, whose pad drops what an early return
//! from there would drop; a call of any other function stays a `call`, and the function
//! is `nounwind`. Loops and recursion are where cancellation is checked, so a function
//! with neither, which calls only functions with neither, can never be where an
//! unwinding begins or passes.

use crate::hir::*;

#[derive(Default)]
struct Facts {
    calls: Vec<FnId>,
    /// A loop, an indirect call, or a check of its own.
    unwinds: bool,
    /// An indirect call, which may be a recursion through a function value.
    indirect: bool,
    /// Whether it writes, compares or hashes a value through glue, which may call a
    /// function of the program's own for it: a `to_string`, or a map's `==`.
    glue: bool,
}

/// Whether the text form, equality and hash of a value of the type are made in place,
/// and never by glue that might call the program.
pub(super) fn plain(ty: &Ty) -> bool {
    matches!(
        ty,
        Ty::Int | Ty::Float | Ty::Bool | Ty::Byte | Ty::Str | Ty::Unit | Ty::Never
    )
}

fn in_block(block: &Block, facts: &mut Facts) {
    for stmt in &block.stmts {
        match stmt {
            Stmt::Let { init, .. } => in_expr(init, facts),
            Stmt::Assign { target, value, .. } => {
                in_expr(target, facts);
                in_expr(value, facts);
            }
            Stmt::Expr(expr) => in_expr(expr, facts),
            Stmt::While { cond, body } => {
                facts.unwinds = true;
                in_cond(cond, facts);
                in_block(body, facts);
            }
            Stmt::ForRange { lo, hi, body, .. } => {
                facts.unwinds = true;
                in_expr(lo, facts);
                in_expr(hi, facts);
                in_block(body, facts);
            }
            Stmt::ForList { list, body, .. } => {
                facts.unwinds = true;
                in_expr(list, facts);
                in_block(body, facts);
            }
        }
    }
    if let Some(value) = &block.value {
        in_expr(value, facts);
    }
}

fn in_cond(cond: &Cond, facts: &mut Facts) {
    match cond {
        Cond::Expr(expr) => in_expr(expr, facts),
        Cond::Bind { value, .. } => in_expr(value, facts),
    }
}

fn in_expr(expr: &Expr, facts: &mut Facts) {
    match &expr.kind {
        ExprKind::Int(_)
        | ExprKind::Float(_)
        | ExprKind::Bool(_)
        | ExprKind::Str(_)
        | ExprKind::Unit
        | ExprKind::Local(_)
        | ExprKind::NoneLit
        | ExprKind::Break
        | ExprKind::Continue
        | ExprKind::Return(None)
        // Making a function value calls nothing; whoever calls it makes an indirect call.
        | ExprKind::Closure { .. }
        | ExprKind::FnRef(_)
        | ExprKind::Location => {}
        ExprKind::Field(inner, _)
        | ExprKind::Unary(_, inner)
        | ExprKind::WrapSome(inner)
        | ExprKind::WrapOk(inner)
        | ExprKind::Retype(inner)
        | ExprKind::Try(inner)
        | ExprKind::Fail(inner)
        | ExprKind::Panic(inner)
        | ExprKind::Return(Some(inner)) => in_expr(inner, facts),
        ExprKind::Binary(op, a, b) => {
            if matches!(op, BinOp::Eq | BinOp::Ne) && !plain(&a.ty) {
                facts.glue = true;
            }
            in_expr(a, facts);
            in_expr(b, facts);
        }
        ExprKind::Index(a, b) | ExprKind::And(a, b) | ExprKind::Or(a, b) => {
            in_expr(a, facts);
            in_expr(b, facts);
        }
        ExprKind::Call { func, args } => {
            facts.calls.push(*func);
            for arg in args {
                in_expr(&arg.expr, facts);
            }
        }
        ExprKind::CallValue { callee, args } => {
            facts.unwinds = true;
            facts.indirect = true;
            in_expr(callee, facts);
            for arg in args {
                in_expr(&arg.expr, facts);
            }
        }
        ExprKind::Intrinsic { name, args } => {
            if crate::intrinsics::waits(name) {
                facts.unwinds = true;
            }
            for arg in args {
                in_expr(arg, facts);
            }
        }
        ExprKind::Builtin(builtin, values) => {
            if matches!(builtin, Builtin::Repr | Builtin::Hash | Builtin::Print) && values.iter().any(|value| !plain(&value.ty)) {
                facts.glue = true;
            }
            for value in values {
                in_expr(value, facts);
            }
        }
        ExprKind::StructLit(_, values)
        | ExprKind::EnumLit(_, _, values)
        | ExprKind::ErrorLit(_, values)
        | ExprKind::ListLit(values)
        | ExprKind::TupleLit(values) => {
            for value in values {
                in_expr(value, facts);
            }
        }
        ExprKind::Interp(parts) => {
            for part in parts {
                if let InterpPart::Value(value, _) = part {
                    if !plain(&value.ty) {
                        facts.glue = true;
                    }
                    in_expr(value, facts);
                }
            }
        }
        ExprKind::Else { expr, alt, .. } => {
            in_expr(expr, facts);
            in_block(alt, facts);
        }
        ExprKind::If { cond, then, otherwise } => {
            in_cond(cond, facts);
            in_block(then, facts);
            if let Some(otherwise) = otherwise {
                in_block(otherwise, facts);
            }
        }
        ExprKind::Match { scrutinee, arms } => {
            in_expr(scrutinee, facts);
            for arm in arms {
                if let Some(guard) = &arm.guard {
                    in_expr(guard, facts);
                }
                in_block(&arm.body, facts);
            }
        }
    }
}

/// For each function: whether it may unwind, and whether it can be reached recursively,
/// which is where its prologue checks for cancellation; and whether glue that writes,
/// compares or hashes may unwind.
pub(super) fn may_unwind(program: &Program) -> (Vec<bool>, Vec<bool>, bool) {
    let count = program.functions.len();
    let facts: Vec<Facts> = program
        .functions
        .iter()
        .map(|function| {
            let mut facts = Facts::default();
            in_block(&function.body, &mut facts);
            facts
        })
        .collect();
    // A function that calls a function value checks as it begins, as a recursive one
    // does: the value may be a way back into it, which the direct calls do not show.
    let recursive: Vec<bool> = recursive(&facts)
        .into_iter()
        .zip(&facts)
        .map(|(recursive, facts)| recursive || facts.indirect)
        .collect();
    let mut bit: Vec<bool> = (0..count).map(|id| facts[id].unwinds || recursive[id]).collect();
    let mut glue = false;
    // Up the calls, and through glue once a function it may call may unwind, until
    // nothing changes.
    let mut changed = true;
    while changed {
        changed = false;
        glue = program
            .to_string
            .values()
            .chain(program.equals.values())
            .chain(program.hashes.values())
            .any(|&id| bit[id]);
        for id in 0..count {
            if !bit[id] && (facts[id].calls.iter().any(|&callee| bit[callee]) || (glue && facts[id].glue)) {
                bit[id] = true;
                changed = true;
            }
        }
    }
    (bit, recursive, glue)
}

/// The functions on a cycle of direct calls (Tarjan's strongly connected components).
fn recursive(facts: &[Facts]) -> Vec<bool> {
    let count = facts.len();
    let mut index = vec![usize::MAX; count];
    let mut low = vec![0; count];
    let mut on_stack = vec![false; count];
    let mut stack: Vec<FnId> = Vec::new();
    let mut result = vec![false; count];
    let mut next = 0;
    for root in 0..count {
        if index[root] != usize::MAX {
            continue;
        }
        // An explicit stack of (function, which of its calls is next), so that a long
        // chain of calls does not exhaust the compiler's own stack.
        let mut work: Vec<(FnId, usize)> = vec![(root, 0)];
        index[root] = next;
        low[root] = next;
        next += 1;
        stack.push(root);
        on_stack[root] = true;
        while let Some(&mut (id, ref mut at)) = work.last_mut() {
            if let Some(&callee) = facts[id].calls.get(*at) {
                *at += 1;
                if callee == id {
                    result[id] = true;
                }
                if index[callee] == usize::MAX {
                    index[callee] = next;
                    low[callee] = next;
                    next += 1;
                    stack.push(callee);
                    on_stack[callee] = true;
                    work.push((callee, 0));
                } else if on_stack[callee] {
                    low[id] = low[id].min(index[callee]);
                }
                continue;
            }
            work.pop();
            if let Some(&(parent, _)) = work.last() {
                low[parent] = low[parent].min(low[id]);
            }
            if low[id] == index[id] {
                let mut members = Vec::new();
                while let Some(member) = stack.pop() {
                    on_stack[member] = false;
                    members.push(member);
                    if member == id {
                        break;
                    }
                }
                if members.len() > 1 {
                    for member in members {
                        result[member] = true;
                    }
                }
            }
        }
    }
    result
}
