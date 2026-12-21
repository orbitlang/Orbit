// This source file is part of the Orbit project.
//
// Licensed under the Apache License v2.0

#include <cassert>

#include <orbit/orbiter/datatype/chan.h>
#include <orbit/orbiter/datatype/closure.h>
#include <orbit/orbiter/datatype/ctbuilder.h>
#include <orbit/orbiter/datatype/dict.h>
#include <orbit/orbiter/datatype/error.h>
#include <orbit/orbiter/datatype/errors.h>
#include <orbit/orbiter/datatype/function.h>
#include <orbit/orbiter/datatype/future.h>
#include <orbit/orbiter/datatype/generator.h>
#include <orbit/orbiter/datatype/nativefunc.h>
#include <orbit/orbiter/datatype/result.h>
#include <orbit/orbiter/datatype/set.h>
#include <orbit/orbiter/datatype/tuple.h>

#include <orbit/orbiter/import/importer.h>

#include <orbit/orbiter/native/ffi.h>
#include <orbit/orbiter/native/loader.h>

#include <orbit/orbiter/excstack.h>
#include <orbit/orbiter/fiber.h>
#include <orbit/orbiter/opcode.h>
#include <orbit/orbiter/orbcall.h>
#include <orbit/orbiter/runtime.h>

#include <orbit/orbiter/vm.h>

using namespace orbiter;
using namespace orbiter::datatype;

// *** Prototypes

// External

bool ObjectAdd(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectSub(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectMul(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectDiv(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectIDiv(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectMod(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectModR(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectAnd(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectOr(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectXor(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectLShift(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectRShift(Isolate *isolate, const OObject *left, const OObject *right, OObject *&result) noexcept;

bool ObjectNeg(Isolate *isolate, const OObject *object, OObject *&result) noexcept;

bool ObjectMoveNot(Isolate *isolate, const OObject *object, OObject *&result) noexcept;

bool ObjectContains(Isolate *isolate, const OObject *container, const OObject *value, bool &out) noexcept;

// Internal

bool CallNative(Fiber *fiber, Function *func, MSize base_sp, U16 argc);

void ExecuteCleanupForPC(VMContext *vm, const FiberContext *context);

// EOF ***

bool ExecDefer(Fiber *fiber) {
    auto *regs = &fiber->vm.regs;

    while (true) {
        auto *defer = fiber->defer_stack.Pop(regs->BP.reg);
        if (defer == nullptr)
            return false;

        auto *func = defer->func;

        if (!defer->func->shared->IsInterpreted()) {
            auto *pending = fiber->panic.current_;

            // A panic already hidden by a finally stays hidden: it is not this call's to show again
            const bool hide = pending != nullptr && pending->frame >= 0;

            if (hide)
                pending->HidePanic();

            CallNative(fiber, func, defer->restorable_SP, defer->argc);

            if (hide)
                pending->ShowPanic();

            if (fiber->panic.current_ != nullptr && fiber->panic.current_ != pending)
                fiber->panic.current_->frame = (MSSize) regs->BP.reg;

            fiber->isolate->dpool_->DeleteDefer(defer);

            continue;
        }

        // Store current context
        regs->IP.reg -= sizeof(MachineWord); // Must re-execute the same opcode; PushState saves the next one
        if (!fiber->PushState(defer->restorable_SP))
            return false;

        fiber->SetContext(func);

        regs->r10.reg = defer->r10;
        regs->r11.reg = defer->r11;
        regs->r12.reg = defer->r12;

        regs->BP.reg = defer->SP + kStackPrologueOffset;

        regs->IP.reg = (PtrSize) func->shared->code->m_code;

        fiber->isolate->dpool_->DeleteDefer(defer);

        return true;
    }
}

bool LoadFromIndex(const Fiber *fiber, OObject *object, const OObject *index, PtrSize &dst) {
    if (O_IS_OBJECT(object)) {
        const auto &ops = O_GET_TYPE_OPS(object);
        if (ops.load_index != nullptr)
            return ops.load_index(object, index, (OObject *&) dst);
    }

    ErrorSetWithObjType(fiber->isolate,
                        TypeError::Details[TypeError::Reason::ID],
                        TypeError::Details[TypeError::Reason::NON_SUBSCRIPTABLE],
                        nullptr,
                        object);

    return false;
}

bool LoadFromSlice(const Fiber *fiber, OObject *object, const OObject *start, const OObject *stop, const OObject *step,
                   PtrSize &dst) {
    if (O_IS_OBJECT(object)) {
        const auto &ops = O_GET_TYPE_OPS(object);
        if (ops.load_slice != nullptr)
            return ops.load_slice(object, start, stop, step, (OObject *&) dst);
    }

    ErrorSetWithObjType(fiber->isolate,
                        TypeError::Details[TypeError::Reason::ID],
                        TypeError::Details[TypeError::Reason::NON_SUBSCRIPTABLE],
                        nullptr,
                        object);

    return false;
}

bool LoadGlobal(const Fiber *fiber, const U16 offset, PtrSize &dst) noexcept {
    const auto *code = fiber->context.code;
    const auto *module = fiber->context.module;

    auto *key = (ORString *) code->unknown_symbols->objects[offset];

    if (module != nullptr) {
        const auto *module_type = O_GET_TYPE(module);

        const auto *prop = TIFindLocalProperty(module_type, (const char *) key->buffer);
        if (prop != nullptr) {
            if (ENUMBITMASK_ISFALSE(prop->detail, PropertyFlag::IS_PUBLIC)
                && module_type->properties.origin != (PtrSize) code) {
                ErrorSetWithObjType(fiber->isolate,
                                    AttributeError::Details[AttributeError::Reason::ID],
                                    AttributeError::Details[AttributeError::Reason::PRIVATE_ACCESS],
                                    (const char *) key->buffer,
                                    (OObject *) module);

                return false;
            }

            if (ENUMBITMASK_ISTRUE(prop->detail, PropertyFlag::IN_OBJECT)) {
                const auto *slot = O_SLOT(module, module_type);

                dst = (PtrSize) slot[prop->slot];

                return true;
            }

            dst = (PtrSize) prop->value;

            return true;
        }
    }

    HOObject out;
    const auto ok = ContextLookup(fiber->context.context, key, out, nullptr);

    dst = (PtrSize) out.get();

    return ok;
}

bool StoreToIndex(const Fiber *fiber, OObject *object, const OObject *index, OObject *value) {
    if (O_IS_OBJECT(object)) {
        const auto &ops = O_GET_TYPE_OPS(object);
        if (ops.store_index != nullptr)
            return ops.store_index(object, index, value);
    }

    ErrorSetWithObjType(fiber->isolate,
                        TypeError::Details[TypeError::Reason::ID],
                        TypeError::Details[TypeError::Reason::NON_SUBSCRIPTABLE],
                        nullptr,
                        object);

    return false;
}

bool UnwindStack(Fiber *fiber, const PtrSize barrier) {
    const auto *context = &fiber->context;
    auto *regs = &fiber->vm.regs;
    const auto *except = ExContextGet(fiber->vm.stack.stack, regs->CP.reg);

    ExecuteCleanupForPC(&fiber->vm, context);

    while (regs->SP.reg > 0) {
        if (fiber->panic.current_ != nullptr)
            fiber->panic.current_->frame = (MSSize) fiber->vm.regs.BP.reg;

        if (ExecDefer(fiber))
            return true;

        if (regs->BP.reg == 0)
            break;

        if (regs->BP.reg == barrier) {
            fiber->PopState();

            return false;
        }

        regs->SP.reg = regs->BP.reg;

        // Load previous frame
        const auto *p_ctx = fiber->PopStateNoCtxRestore();

        if (context == &fiber->context) {
            if (context->func != nullptr && O_IS_TYPE(context->func, InstanceType::GENERATOR)) {
                ((Generator *) context->func)->state = GeneratorState::EXHAUSTED;
                ((Generator *) context->func)->acquired = 0;
            }
        }

        context = p_ctx;

        // This can only occur if the code is executing in a spawned fiber
        if (context->code == nullptr)
            return false;

        ExecuteCleanupForPC(&fiber->vm, context);

        // Is there at least one exception handler?
        if (except != nullptr && except->key == regs->BP.reg) {
            stratum::util::MemoryCopy(&fiber->context.context, context, sizeof(FiberContext));

            if (except->catch_off != 0)
                regs->IP.reg = (PtrSize) fiber->context.code->m_code + except->catch_off;

            return true;
        }

        if (context->func != nullptr && O_IS_TYPE(context->func, InstanceType::GENERATOR)) {
            ((Generator *) context->func)->state = GeneratorState::EXHAUSTED;
            ((Generator *) context->func)->acquired = 0;
        }
    }

    return false;
}

bool VMGetIter(const Fiber *fiber, OObject *object, PtrSize *dst) {
    if (O_IS_OBJECT(object)) {
        const auto *type = (TypeInfoOps *) O_GET_TYPE(object);

        // Generator fast path
        if (type->type.i_type == InstanceType::GENERATOR) {
            *dst = (PtrSize) object;

            return true;
        }

        if (type->ops.get_iter != nullptr) {
            *dst = (PtrSize) type->ops.get_iter(object);

            return true;
        }
    }

    ErrorSetWithObjType(fiber->isolate,
                        TypeError::Details[TypeError::Reason::ID],
                        TypeError::Details[TypeError::Reason::NON_ITERABLE],
                        nullptr,
                        object);

    return false;
}

static CallResult Call(Fiber *fiber, Function *func, const ArgumentBinder &binder) {
    auto *regs = &fiber->vm.regs;

    if (!func->shared->IsInterpreted()) {
        if (CallNative(fiber, func, binder.ArgsBaseSP(), binder.StackArgs()))
            return CallResult::DONE;

        return CallResult::ERROR;
    }

    if (func->shared->IsAsync()) {
        const auto size = binder.StackArgsBytes();

        regs->RR.reg = (PtrSize) Orbiter::GetInstance()->EvalAsync(func,
                                                                   (fiber->vm.stack.stack + regs->SP.reg) - size,
                                                                   size).get();

        regs->SP.reg -= size;

        return CallResult::DONE;
    }

    if (!fiber->PushState(binder.ArgsBaseSP()))
        return CallResult::ERROR;

    // Load new context
    fiber->SetContext(func);

    regs->BP.reg = regs->SP.reg;

    return CallResult::CONTINUE;
}

// *********************************************************************************************************************
// EOF
// *********************************************************************************************************************

bool CallNative(Fiber *fiber, Function *func, const MSize base_sp, const U16 argc) {
    constexpr auto kInlineArgs = 10;

    OObject *args[kInlineArgs];

    const auto ptr_base_sp = fiber->vm.stack.stack + base_sp;
    const auto sp_offset = argc * sizeof(void *);

    auto **p_args = args;

    memory::IsolateAllocator allocator(fiber->isolate);
    if (argc > kInlineArgs) {
        p_args = allocator.alloc<OObject *>(sp_offset);
        if (p_args == nullptr) {
            fiber->vm.regs.SP.reg = base_sp;

            return false;
        }
    }

    memory::MemoryCopy(p_args, ptr_base_sp, sp_offset);

    auto idx = argc;
    OObject *rest = func->shared->IsVariadic() ? ((OObject **) ptr_base_sp)[idx++] : nullptr;
    OObject *kwargs = func->shared->IsKWargs() ? ((OObject **) ptr_base_sp)[idx] : nullptr;

    const auto last_exc = fiber->panic.current_;

    const auto result = func->shared->func(func, p_args, rest, kwargs, argc);

    if (p_args != args)
        allocator.free(p_args);

    fiber->vm.regs.RR.reg = (PtrSize) result.get();
    fiber->vm.regs.SP.reg = base_sp;

    return last_exc == fiber->panic.current_;
}

bool LoadFromObjectProp(const Fiber *fiber, const Function *func, OObject *obj, const LoadObjectPropFlags flags,
                        const U16 offset, OObject **out) {
    const auto *code = fiber->context.code;
    const auto *key = (ORString *) code->unknown_symbols->objects[offset];

    const bool obj_is_type = O_IS_OBJECT(obj) && !O_GET_RC(obj).IsInstance();

    const auto *type = obj_is_type ? O_GET_TYPE(obj) : GetTypeInfoFromObject(fiber->isolate, obj);

    const TypeInfo *target_type = nullptr;
    PropertyDescriptor *prop = nullptr;

    if (ENUMBITMASK_ISTRUE(flags, LoadObjectPropFlags::SUPER)) {
        target_type = GetSuper(type, func->shared->owner_type);
        while (target_type != nullptr) {
            prop = TIFindLocalProperty(target_type, (const char *) key->buffer);
            if (prop != nullptr)
                break;

            target_type = GetSuper(type, target_type);
        }
    } else {
        if (obj_is_type)
            prop = TIFindProperty((TypeInfo *) obj, &target_type, (const char *) key->buffer);

        if (prop == nullptr)
            prop = TIFindProperty(type, &target_type, (const char *) key->buffer);
    }

    if (prop == nullptr) {
        char error[24];

        GetTypeName(fiber->isolate, obj, error, sizeof(error));

        ErrorSet(fiber->isolate,
                 AttributeError::Details[AttributeError::Reason::ID],
                 nullptr,
                 AttributeError::Details[AttributeError::Reason::NOT_FOUND],
                 error,
                 (const char *) key->buffer);

        return false;
    }

    if (ENUMBITMASK_ISFALSE(prop->detail, PropertyFlag::IS_PUBLIC) && type->properties.origin != (PtrSize) code) {
        if (func == nullptr
            || func->shared->owner_type == nullptr
            || (ENUMBITMASK_ISFALSE(prop->detail, PropertyFlag::IS_PROTECTED)
                && !IsTypeExtends(type, func->shared->owner_type))) {
            ErrorSetWithObjType(fiber->isolate,
                                AttributeError::Details[AttributeError::Reason::ID],
                                AttributeError::Details[AttributeError::Reason::PRIVATE_ACCESS],
                                (const char *) key->buffer, obj);

            return false;
        }
    }

    if (ENUMBITMASK_ISTRUE(prop->detail, PropertyFlag::IN_OBJECT)) {
        const auto *slot = O_SLOT(obj, target_type);

        *out = slot[prop->slot];

        return true;
    }

    *out = prop->value;

    return true;
}

bool StoreToObjectProp(const Fiber *fiber, const Function *func, OObject *obj, OObject *value,
                       const LoadObjectPropFlags flags, const U16 offset) {
    const auto *code = fiber->context.code;
    const auto *type = GetTypeInfoFromObject(fiber->isolate, obj);

    const auto *key = (ORString *) code->unknown_symbols->objects[offset];
    const PropertyDescriptor *prop = nullptr;

    if (ENUMBITMASK_ISTRUE(flags, LoadObjectPropFlags::SUPER))
        type = O_GET_TYPE(func->shared->owner_type);

    const TypeInfo *target_type = nullptr;
    prop = TIFindProperty(type, &target_type, (const char *) key->buffer);
    if (prop == nullptr) {
        char error[24];

        GetTypeName(fiber->isolate, obj, error, sizeof(error));

        ErrorSet(fiber->isolate,
                 AttributeError::Details[AttributeError::Reason::ID],
                 nullptr,
                 AttributeError::Details[AttributeError::Reason::NOT_FOUND],
                 error,
                 (const char *) key->buffer);

        return false;
    }

    if (ENUMBITMASK_ISFALSE(prop->detail, PropertyFlag::IS_PUBLIC)) {
        if (func == nullptr
            || func->shared->owner_type == nullptr
            || ENUMBITMASK_ISFALSE(prop->detail, PropertyFlag::IS_PROTECTED)
            || !IsTypeExtends(type, func->shared->owner_type)) {
            ErrorSetWithObjType(fiber->isolate,
                                AttributeError::Details[AttributeError::Reason::ID],
                                AttributeError::Details[AttributeError::Reason::PRIVATE_ACCESS],
                                (const char *) key->buffer, obj);

            return false;
        }
    }

    if (ENUMBITMASK_ISTRUE(prop->detail, PropertyFlag::IS_CONSTANT)) {
        ErrorSet(fiber->isolate,
                 AttributeError::Details[AttributeError::Reason::ID],
                 nullptr,
                 AttributeError::Details[AttributeError::Reason::CONSTANT_ASSIGN],
                 (const char *) key->buffer);

        return false;
    }

    if (ENUMBITMASK_ISTRUE(prop->detail, PropertyFlag::IN_OBJECT)) {
        auto *slot = O_SLOT(obj, target_type);

        slot[prop->slot] = memory::GC::WriteBarrier(obj, value);
    }

    return true;
}

int CallGenerator(Fiber *fiber, Generator *gen, const U16 total_args, const CallMode mode, const bool exhausted_error) {
    auto *regs = &fiber->vm.regs;
    const auto *stack = &fiber->vm.stack;
    const auto SP = regs->SP.reg;

    if (total_args != 0 || mode != CallMode::FASTCALL) {
        ErrorSet(fiber->isolate,
                 TypeError::Details[TypeError::Reason::ID],
                 nullptr,
                 TypeError::Details[TypeError::Reason::GENERATOR_INVALID_CALL]);

        return (int) CallResult::ERROR;
    }

    PtrSize actual = 0;
    if (!gen->acquired.compare_exchange_strong(actual, (PtrSize) fiber))
        return (int) CallResult::BUSY;

    if (gen->state == GeneratorState::EXHAUSTED) {
        gen->acquired = 0;

        if (!exhausted_error)
            return (int) CallResult::EXHAUST;

        ErrorSet(fiber->isolate,
                 StopIterationError::Details[StopIterationError::Reason::ID],
                 nullptr,
                 StopIterationError::Details[StopIterationError::Reason::GENERATOR_EXHAUSTED]);

        return (int) CallResult::ERROR;
    }

    // Load registers
    stratum::util::MemoryCopy(regs, gen->regs_dump, kGeneralPurposeRegistersCount * sizeof(void *));

    // Load generator params (params region size in bytes)
    const auto params_length = (unsigned char *) gen->stack - (unsigned char *) gen->params;
    stratum::util::MemoryCopy(stack->stack + regs->SP.reg, gen->params, params_length);
    regs->SP.reg += params_length;

    // Store current context
    fiber->PushState(SP);

    const auto BP = regs->SP.reg;

    // Load generator stack
    if (gen->stack_size > 0) {
        stratum::util::MemoryCopy(stack->stack + regs->SP.reg, gen->stack, gen->stack_size);
        regs->SP.reg += gen->stack_size;
    }

    // Load context into fiber
    const auto func = gen->base;
    fiber->context.context = func->shared->context;
    fiber->context.module = func->shared->module;
    fiber->context.code = func->shared->code;
    fiber->context.func = (OObject *) gen;

    regs->BP.reg = BP;
    regs->IP.reg = gen->IP;

    gen->state = GeneratorState::RUNNING;

    return (int) CallResult::CONTINUE;
}

int VMGetIterNext(Fiber *fiber, OObject *object, PtrSize *dst) {
    if (O_IS_OBJECT(object)) {
        if (O_IS_TYPE(object, InstanceType::GENERATOR))
            return CallGenerator(fiber, (Generator *) object, 0, CallMode::FASTCALL, false);

        const auto &ops = O_GET_TYPE_OPS(object);
        if (ops.iter_next != nullptr)
            return (int) ops.iter_next(object, (OObject **) dst);
    }

    ErrorSetWithObjType(fiber->isolate,
                        RuntimeError::Details[RuntimeError::Reason::ID],
                        RuntimeError::Details[RuntimeError::Reason::ITER_NEXT_NOT_IMPLEMENTED],
                        nullptr,
                        object);

    return (int) CallResult::ERROR;
}

void ExecuteCleanupForPC(VMContext *vm, const FiberContext *context) {
    const auto ip = vm->regs.IP.reg;
    if (ip >= (PtrSize) context->code->m_end)
        return;

    vm->regs.IP.reg = (PtrSize) context->code->m_end;

    const auto count = context->code->cleanup.length;
    if (count == 0)
        return;

    PtrSize ignore = 0;

    const auto *ex_ctx = ExContextGet(vm->stack.stack, vm->regs.CP.reg);
    if (ex_ctx != nullptr && ex_ctx->key == vm->regs.BP.reg) {
        ignore = (PtrSize) (context->code->m_code + ex_ctx->catch_off);

        if (ex_ctx->finally_off != 0)
            ignore = (PtrSize) (context->code->m_code + ex_ctx->finally_off);
    }

    const auto *table = context->code->cleanup.entries;
    for (auto i = count - 1; i >= 0; i--) {
        const auto *entry = table + i;

        if (ip < (PtrSize) entry->m_start || ip >= (PtrSize) entry->m_end)
            continue;

        if (ignore >= (PtrSize) entry->m_start && ignore <= (PtrSize) entry->m_end)
            continue;

        const auto *value = *((OObject **) (vm->stack.stack + (vm->regs.BP.reg + (entry->slot * sizeof(void *)))));

        switch (entry->type) {
            case OPCode::SYNC_EXIT:
                MonitorRelease(value);
                break;
            default:
                assert(false);
                break;
        }
    }
}

void ReleaseExceptionContext(const Fiber *fiber, Registers *regs) {
    auto *ctx = ExContextGet(fiber->vm.stack.stack, regs->CP.reg);

    assert(ctx!=nullptr);

    // The finally of this context hid a panic and is being left another way (a new panic
    // escaping it, a return or a break): the hidden panic is visible again
    if (ctx->info.HasHiddenPanic()) {
        for (auto *panic = fiber->panic.current_; panic != nullptr; panic = panic->prev) {
            if (panic->frame < 0) {
                panic->ShowPanic();
                break;
            }
        }
    }

    regs->CP.reg = ctx->info.prev();

    memory::MemoryZero(ctx, sizeof(ExceptionContext));
}

void Return(Fiber *fiber, const PtrSize barrier) {
    auto *regs = &fiber->vm.regs;
    auto *func = fiber->context.func;

    if (regs->BP.reg > 0) {
        ExecuteCleanupForPC(&fiber->vm, &fiber->context);

        fiber->PopState();

        if (regs->BP.reg < barrier)
            return;

        if (O_IS_TYPE(func, InstanceType::GENERATOR)) {
            ((Generator *) func)->state = GeneratorState::EXHAUSTED;
            ((Generator *) func)->acquired = 0;
        }

        return;
    }

    // Module
    regs->IP.reg = (PtrSize) fiber->context.code->m_end;
}

void SaveGenerator(Fiber *fiber) {
    auto *regs = &fiber->vm.regs;
    const auto *stack = &fiber->vm.stack;

    auto *gen = (Generator *) fiber->context.func;

    // Store stack
    gen->stack_size = regs->SP.reg - regs->BP.reg;
    stratum::util::MemoryCopy(gen->stack, stack->stack + regs->BP.reg, gen->stack_size);

    // Dump the current registers into the generator
    stratum::util::MemoryCopy(gen->regs_dump, regs, kGeneralPurposeRegistersCount * sizeof(void *));

    // Save the IP and advance it to the next instruction
    gen->IP = regs->IP.reg + sizeof(MachineWord);

    fiber->PopState();

    // The bulk dumps above (stack + registers) bypass the write barrier: an old
    // generator may now hold references to young objects. Re-establish the
    // generational invariant by barriering the freshly-captured references.
    for (auto *cursor = gen->regs_dump; cursor < gen->params; cursor++)
        if (O_IS_OBJECT(*cursor))
            memory::GC::WriteBarrier((OObject *) gen, *cursor);

    for (U32 i = 0; i < gen->stack_size; i += sizeof(void *)) {
        auto *param = *(OObject **) ((unsigned char *) gen->stack + i);
        if (O_IS_OBJECT(param))
            memory::GC::WriteBarrier((OObject *) gen, param);
    }

    gen->acquired = 0;
}

OObject *orbiter::eval(Fiber *fiber, PtrSize barrier) {
#define TARGET_OP(op)   case OPCode::op:
#define CGOTO           continue
#define DISPATCH        \
NEXT_IP;                \
CGOTO

#define FETCH                   (*((MachineWord *) regs->IP.reg))
#define FETCH_OP(instr)         ((OPCode) (instr >> 24))

#define NEXT_IP                 (regs->IP.reg += sizeof(MachineWord))
#define JMP_TO(offset)          (regs->IP.reg = (PtrSize) code->m_code + offset)

#define REGISTER_PTR(registers, n)  ((PtrSize *) (((Register *) (registers)) + (n)))
#define REGISTER(registers, n)      (*REGISTER_PTR(registers, n))

#define REG_N(n)                REGISTER(regs, n)
#define REG_RR                  REG_N(13)
#define REG_BP                  REG_N(14)
#define REG_SP                  REG_N(15)

#define REG_IP                  (regs->IP.reg)

#define FETCH_R_DST(instr)          ((instr >> 20) & 0xFu)
#define FETCH_F_DST(target, instr)  ((target) FETCH_R_DST(instr))
#define FETCH_R_SRC(instr)          ((instr >> 16) & 0xFu)
#define FETCH_F_SRC(target, instr)  ((target) FETCH_R_SRC(instr))
#define FETCH_R_RSRC(instr)         ((instr >> 12) & 0xFu)
#define FETCH_J_SRC(instr)          FETCH_R_DST(instr)
#define FETCH_IMM(instr)            ((instr) & 0xFFFFu)
#define FETCH_SMI_8BIT(instr)       (O_TO_SMI(((instr) & 0xFFu)))

#define ACCESS_REG_DST(inst)        (REG_N(FETCH_R_DST(inst)))
#define ACCESS_REG_SRC(inst)        (REG_N(FETCH_R_SRC(inst)))

#define ACCESS_STACK_BP(offset) ((PtrSize *)(stack->stack + (regs->BP.reg + (offset))))
#define ACCESS_STACK_SP(offset) ((PtrSize *)(stack->stack + (regs->SP.reg + (offset))))
#define LOAD_FROM_STACK         ACCESS_STACK_SP((-sizeof(void *)))
#define CHECK_PREEMPT           do {                            \
        if(barrier == 0 && --fiber->vm.preempt_tick == 0)       \
        {                                                       \
            fiber->state = FiberState::YIELDED;                 \
            return nullptr;                                     \
        }                                                       \
    } while(0)

    ArgumentBinder binder;

    auto *regs = &fiber->vm.regs;
    auto *stack = &fiber->vm.stack;

    OObject *result;

    U8 dst;
    U8 src;

    fiber->state = FiberState::RUNNING;

BEGIN:
    auto *code = fiber->context.code;
    if (code == nullptr)
        return (OObject *) regs->RR.reg;

    auto *this_func = (Function *) fiber->context.func;
    if (this_func != nullptr && O_IS_TYPE(this_func, InstanceType::GENERATOR))
        this_func = ((Generator *) this_func)->base;

    OObject **module_slots = nullptr;
    if (fiber->context.module != nullptr)
        module_slots = O_SLOT(fiber->context.module, O_GET_TYPE(fiber->context.module));

    if (fiber->panic.current_ != nullptr && fiber->panic.current_->frame == (MSSize) REG_BP)
        goto ERROR;

CATCH_FINALLY:
    while (regs->IP.reg < (PtrSize) code->m_end) {
        const auto instr = FETCH;

        switch (FETCH_OP(instr)) {
            TARGET_OP(ADD) {
                const auto flag = (AddSubFlags) ((instr >> 8) & 0xFu);

                if (!ObjectAdd(
                    fiber->isolate,
                    (OObject *) ACCESS_REG_SRC(instr),
                    (OObject *) ((flag == AddSubFlags::IMM8) ? FETCH_SMI_8BIT(instr) : REG_N(FETCH_R_RSRC(instr))),
                    result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(SUB) {
                const auto flag = (AddSubFlags) ((instr >> 8) & 0xFu);

                if (!ObjectSub(
                    fiber->isolate,
                    (OObject *) ACCESS_REG_SRC(instr),
                    (OObject *) ((flag == AddSubFlags::IMM8) ? FETCH_SMI_8BIT(instr) : REG_N(FETCH_R_RSRC(instr))),
                    result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(MUL) {
                const auto flag = (AddSubFlags) ((instr >> 8) & 0xFu);

                if (!ObjectMul(
                    fiber->isolate,
                    (OObject *) ACCESS_REG_SRC(instr),
                    (OObject *) ((flag == AddSubFlags::IMM8) ? FETCH_SMI_8BIT(instr) : REG_N(FETCH_R_RSRC(instr))),
                    result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(DIV) {
                const auto flag = (DivFlags) ((instr >> 8) & 0xFu);
                auto right = (OObject *) REG_N(FETCH_R_RSRC(instr));

                if (ENUMBITMASK_ISTRUE(flag, DivFlags::IMM8))
                    right = (OObject *) ((PtrSize) FETCH_SMI_8BIT(instr));

                if (ENUMBITMASK_ISFALSE(flag, DivFlags::FLOAT)) {
                    if (!ObjectIDiv(fiber->isolate, (OObject *) ACCESS_REG_SRC(instr), right, result))
                        goto ERROR;
                } else {
                    if (!ObjectDiv(fiber->isolate, (OObject *) ACCESS_REG_SRC(instr), right, result))
                        goto ERROR;
                }

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(MOD) {
                const auto flag = (DivFlags) ((instr >> 8) & 0xFu);
                auto right = (OObject *) REG_N(FETCH_R_RSRC(instr));

                if (ENUMBITMASK_ISTRUE(flag, DivFlags::IMM8))
                    right = (OObject *) ((PtrSize) FETCH_SMI_8BIT(instr));

                if (ENUMBITMASK_ISTRUE(flag, DivFlags::FLOAT)) {
                    if (!ObjectModR(fiber->isolate, (OObject *) ACCESS_REG_SRC(instr), right, result))
                        goto ERROR;
                } else {
                    if (!ObjectMod(fiber->isolate, (OObject *) ACCESS_REG_SRC(instr), right, result))
                        goto ERROR;
                }

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(AND) {
                if (!ObjectAnd(fiber->isolate,
                               (OObject *) ACCESS_REG_SRC(instr),
                               (OObject *) REG_N(FETCH_R_RSRC(instr)),
                               result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(OR) {
                if (!ObjectOr(fiber->isolate,
                              (OObject *) ACCESS_REG_SRC(instr),
                              (OObject *) REG_N(FETCH_R_RSRC(instr)),
                              result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(XOR) {
                if (!ObjectXor(fiber->isolate,
                               (OObject *) ACCESS_REG_SRC(instr),
                               (OObject *) REG_N(FETCH_R_RSRC(instr)),
                               result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(SHLR) {
                if (!ObjectLShift(fiber->isolate,
                                  (OObject *) ACCESS_REG_SRC(instr),
                                  (OObject *) REG_N(FETCH_R_RSRC(instr)),
                                  result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(SHLI) {
                if (!ObjectLShift(fiber->isolate,
                                  (OObject *) ACCESS_REG_SRC(instr),
                                  (OObject *) ((PtrSize) O_TO_SMI(FETCH_IMM(instr))),
                                  result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(SHRR) {
                if (!ObjectRShift(fiber->isolate,
                                  (OObject *) ACCESS_REG_SRC(instr),
                                  (OObject *) REG_N(FETCH_R_RSRC(instr)),
                                  result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(SHRI) {
                if (!ObjectRShift(fiber->isolate,
                                  (OObject *) ACCESS_REG_SRC(instr),
                                  (OObject *) ((PtrSize) O_TO_SMI(FETCH_IMM(instr))),
                                  result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(MEMB) {
                const auto flags = (MembershipFlags) ((instr >> 8) & 0xFu);
                bool out;

                if (!ObjectContains(fiber->isolate,
                                    (OObject *) REG_N(FETCH_R_SRC(instr)),
                                    (OObject *) REG_N(FETCH_R_RSRC(instr)),
                                    out))
                    goto ERROR;

                if (flags == MembershipFlags::NOT_IN)
                    out = !out;

                ACCESS_REG_DST(instr) = (PtrSize) BOOL_TO_OBOOL(out);

                DISPATCH;
            }
            TARGET_OP(CMP) {
                const auto src_l = FETCH_R_SRC(instr);
                const auto src_r = FETCH_R_RSRC(instr);
                const auto flags = (ComparisonMode) ((instr >> 8) & 0xFu);

                auto res = Compare((const OObject *) REG_N(src_l), (const OObject *) REG_N(src_r), flags);
                if (res < 0)
                    goto ERROR;

                ACCESS_REG_DST(instr) = BOOL_TO_OBOOL(res>0);

                DISPATCH;
            }
            TARGET_OP(EQ) {
                const auto src_l = FETCH_R_SRC(instr);
                const auto src_r = FETCH_R_RSRC(instr);
                const auto flags = (EqualityMode) ((instr >> 8) & 0xFu);
                bool res;

                const auto ok = flags == EqualityMode::NORMAL
                                    ? Equal((const OObject *) REG_N(src_l), (const OObject *) REG_N(src_r), res)
                                    : EqualStrict((const OObject *) REG_N(src_l), (const OObject *) REG_N(src_r), res);
                if (!ok)
                    goto ERROR;

                ACCESS_REG_DST(instr) = BOOL_TO_OBOOL(res);

                DISPATCH;
            }
            TARGET_OP(ISTP) {
                const auto src_l = (OObject *) REG_N(FETCH_R_SRC(instr));
                const auto src_r = (OObject *) REG_N(FETCH_R_RSRC(instr));
                bool out = false;

                if (!O_IS_OBJECT(src_r) || O_GET_RC(src_r).IsInstance()) {
                    ErrorSetWithObjType(fiber->isolate,
                                        TypeError::Details[TypeError::Reason::ID],
                                        TypeError::Details[TypeError::Reason::IS_NON_TYPE],
                                        nullptr,
                                        src_r);

                    goto ERROR;
                }

                const TypeInfo *self_type = GetTypeInfoFromObject(fiber->isolate, src_l);
                if (self_type != nullptr) {
                    const auto *target = (TypeInfo *) src_r;

                    out = self_type == target || IsTypeExtends(self_type, target);
                }

                ACCESS_REG_DST(instr) = BOOL_TO_OBOOL(out);

                DISPATCH;
            }
            TARGET_OP(MVN) {
                if (!ObjectMoveNot(fiber->isolate, (OObject *) ACCESS_REG_SRC(instr), result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(NEG) {
                if (!ObjectNeg(fiber->isolate, (OObject *) ACCESS_REG_SRC(instr), result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(NOT) {
                auto *value = (OObject *) ACCESS_REG_SRC(instr);

                ACCESS_REG_DST(instr) = BOOL_TO_OBOOL(!IsTrue(value));

                DISPATCH;
            }
            TARGET_OP(PANIC) {
                const auto value = (OObject *) ACCESS_REG_SRC(instr);

                if (!O_IS_OBJECT(value) || !O_IS_TYPE(value, InstanceType::ERROR)) {
                    ErrorSet(fiber->isolate,
                             TypeError::Details[TypeError::Reason::ID],
                             nullptr,
                             TypeError::Details[(int) TypeError::Reason::PANIC],
                             fiber->isolate->primitive[(int) InstanceType::ERROR]->name);

                    goto ERROR;
                }

                fiber->RaisePanic(value);

                goto ERROR;
            }
            TARGET_OP(RET) {
                REG_RR = ACCESS_REG_SRC(instr);

                Return(fiber, barrier);

                if (regs->BP.reg < barrier)
                    return (OObject *) REG_RR;

                goto BEGIN;
            }
            TARGET_OP(RETSUB) {
                REG_RR = ACCESS_REG_SRC(instr);

                fiber->PopState();

                goto BEGIN;
            }
            TARGET_OP(YLD) {
                REG_RR = ACCESS_REG_SRC(instr);

                SaveGenerator(fiber);

                goto BEGIN;
            }
            TARGET_OP(AWAIT) {
                auto *future = (Future *) ACCESS_REG_SRC(instr);

                if (!O_IS_OBJECT(future) || !O_IS_TYPE(future, InstanceType::FUTURE)) {
                    ErrorSetWithObjType(fiber->isolate,
                                        TypeError::Details[TypeError::Reason::ID],
                                        TypeError::Details[TypeError::Reason::MISMATCH],
                                        fiber->isolate->primitive[(int) InstanceType::FUTURE]->name,
                                        (OObject *) future);

                    goto ERROR;
                }

                if (barrier != 0 && future->state == FutureState::PENDING) {
                    ErrorSet(fiber->isolate,
                             RuntimeError::Details[RuntimeError::Reason::ID],
                             nullptr,
                             RuntimeError::Details[RuntimeError::Reason::SUSPEND_IN_SYNC_CALL],
                             "await a pending future");

                    goto ERROR;
                }

                if (FutureAsyncAwait(future)) {
                    fiber->state = FiberState::SUSPENDED_RETRY;

                    return nullptr;
                }

                if (future->state == FutureState::REJECTED) {
                    fiber->RaisePanic(future->result);

                    goto ERROR;
                }

                ACCESS_REG_DST(instr) = (PtrSize) future->result;

                DISPATCH;
            }
            TARGET_OP(CALL) {
                const auto flags = FETCH_F_DST(CallMode, instr);
                const auto p_count = FETCH_IMM(instr);

                auto func = (Function *) ACCESS_REG_SRC(instr);

                int res;

                if (O_IS_OBJECT(func) && O_IS_TYPE(func, InstanceType::GENERATOR)) {
                    res = CallGenerator(fiber, (Generator *) func, p_count, flags, true);
                    if (res == (int) CallResult::ERROR)
                        goto ERROR;

                    if (res == (int) CallResult::BUSY) {
                        // BUSY sets no wakeup registration (the CALL is simply re-executed
                        // on resume), so erroring here leaves nothing dangling.
                        if (barrier != 0) {
                            ErrorSet(fiber->isolate,
                                     RuntimeError::Details[RuntimeError::Reason::ID],
                                     nullptr,
                                     RuntimeError::Details[RuntimeError::Reason::SUSPEND_IN_SYNC_CALL],
                                     "wait for a busy generator");

                            goto ERROR;
                        }

                        fiber->state = FiberState::YIELDED;
                        return nullptr;
                    }

                    goto BEGIN;
                }

                auto call_res = binder.Bind(fiber, func, p_count, flags);
                if (call_res == CallResult::ERROR)
                    goto ERROR;

                if (call_res == CallResult::DONE) {
                    DISPATCH;
                }

                if (func->shared->IsGenerator()) {
                    // The whole argument region, not the bound count: the binder pushes
                    // slots it does not count (the rest list, the kwargs dict).
                    const auto param_size = REG_SP - binder.ArgsBaseSP();

                    REG_RR = (PtrSize) GeneratorNew(fiber, func, param_size).get();

                    // Release the stack; the call is complete, and the parameters have been copied,
                    // ready for later execution
                    REG_SP = binder.ArgsBaseSP();

                    DISPATCH;
                }

                call_res = Call(fiber, func, binder);
                if (call_res == CallResult::CONTINUE) {
                    CHECK_PREEMPT;

                    goto BEGIN;
                }

                if (call_res == CallResult::ERROR)
                    goto ERROR;

                if (fiber->state == FiberState::SUSPENDED_IO || fiber->state == FiberState::SUSPENDED_RETRY)
                    return nullptr;

                DISPATCH;
            }
            TARGET_OP(NTCALL) {
                const auto p_count = FETCH_IMM(instr);
                const auto old_SP = regs->SP.reg - (p_count * sizeof(void *));

                const auto func = (Function *) ACCESS_REG_SRC(instr);

                if (!O_IS_OBJECT(func) || !O_IS_TYPE(func, InstanceType::NATIVE_FUNC)) {
                    ErrorSetWithObjType(fiber->isolate,
                                        TypeError::Details[TypeError::Reason::ID],
                                        TypeError::Details[TypeError::Reason::NON_CALLABLE],
                                        nullptr,
                                        (OObject *) func);

                    goto ERROR;
                }

                HOObject res;

                if (!native::CallFunction(fiber->isolate,
                                          res,
                                          (NativeFunc *) func,
                                          (OObject **) (stack->stack + old_SP),
                                          p_count))
                    goto ERROR;

                REG_RR = (PtrSize) res.get();

                regs->SP.reg = old_SP;

                DISPATCH;
            }
            TARGET_OP(SPWN) {
                const auto flags = FETCH_F_DST(CallMode, instr);
                const auto p_count = FETCH_IMM(instr);

                auto func = (Function *) ACCESS_REG_SRC(instr);

                if (O_IS_OBJECT(func) && O_IS_TYPE(func, InstanceType::GENERATOR)) {
                    ErrorSet(fiber->isolate,
                             TypeError::Details[TypeError::Reason::ID],
                             nullptr,
                             TypeError::Details[TypeError::Reason::GENERATOR_SPAWN]);

                    goto ERROR;
                }

                if (binder.Bind(fiber, func, p_count, flags) == CallResult::ERROR)
                    goto ERROR;

                const auto size = binder.StackArgsBytes();
                if (!Orbiter::GetInstance()->EvalAsync(func,
                                                       (fiber->vm.stack.stack + regs->SP.reg) - size,
                                                       size).get())
                    goto ERROR;

                regs->RR.reg = 0;
                regs->SP.reg -= size;

                DISPATCH;
            }
            TARGET_OP(DEFER) {
                const auto flags = FETCH_F_DST(CallMode, instr);
                const auto p_count = FETCH_IMM(instr);

                auto func = (Function *) ACCESS_REG_SRC(instr);

                if (binder.Bind(fiber, func, p_count, flags) == CallResult::ERROR)
                    goto ERROR;

                auto *defer = fiber->isolate->dpool_->NewDefer();
                if (defer == nullptr)
                    goto ERROR;

                defer->func = func;

                defer->argc = binder.StackArgs();
                defer->restorable_SP = binder.ArgsBaseSP();

                defer->r10 = regs->r10.reg;
                defer->r11 = regs->r11.reg;
                defer->r12 = regs->r12.reg;
                defer->SP = regs->SP.reg;

                fiber->defer_stack.Push(defer, REG_BP);

                DISPATCH;
            }
            TARGET_OP(EXECDEFER) {
                if (ExecDefer(fiber))
                    goto BEGIN;

                DISPATCH;
            }
            TARGET_OP(EXECSUB) {
                const auto sproc = (Code *) ACCESS_REG_SRC(instr);

                if (!stack->Check(fiber->isolate, regs->SP.reg, sproc->stack_size + kStackPrologueOffset))
                    goto ERROR;

                if (!fiber->PushState(regs->SP.reg))
                    goto ERROR;

                // Load new context
                fiber->SetContext(fiber->context.context, fiber->context.module, sproc);

                regs->BP.reg = regs->SP.reg;

                goto BEGIN;
            }
            TARGET_OP(LDCODE) {
                const auto imm = FETCH_IMM(instr);

                ACCESS_REG_DST(instr) = (PtrSize) code->codes->objects[imm];

                DISPATCH;
            }
            TARGET_OP(LDCST) {
                const auto flags = (LoadConstantMode) FETCH_R_SRC(instr);
                const auto imm = FETCH_IMM(instr);

                if (flags == LoadConstantMode::OFFSET)
                    ACCESS_REG_DST(instr) = (PtrSize) code->static_resources->objects[imm];
                else if (flags == LoadConstantMode::TRUE)
                    ACCESS_REG_DST(instr) = kOddBallTRUE;
                else if (flags == LoadConstantMode::FALSE)
                    ACCESS_REG_DST(instr) = kOddBallFALSE;
                else if (flags == LoadConstantMode::NIL)
                    ACCESS_REG_DST(instr) = (PtrSize) kOddBallNIL;

                DISPATCH;
            }
            TARGET_OP(LDIMM) {
                const auto imm = (MSize) FETCH_IMM(instr);
                const auto shift = (instr >> 16) & 0x0F;

                dst = FETCH_R_DST(instr);

                REG_N(dst) = shift == 0
                                 ? O_TO_SMI(imm)
                                 : O_TO_SMI(O_FROM_SMI(REG_N(dst)) | (imm << (16 * shift)));

                DISPATCH;
            }
            TARGET_OP(MOV) {
                ACCESS_REG_DST(instr) = ACCESS_REG_SRC(instr);

                DISPATCH;
            }
            TARGET_OP(SETPROP) {
                const auto offset = FETCH_IMM(instr);

                auto *tp = (TypeInfo *) ACCESS_REG_DST(instr);
                const auto *key = (ORString *) code->unknown_symbols->objects[offset];
                auto *value = (OObject *) ACCESS_REG_SRC(instr);

                auto prop = TIFindLocalProperty(tp, (const char *) key->buffer);
                if (prop == nullptr) {
                    // FIXME: error
                    assert(false);
                }

                assert(prop->value==nullptr);

                prop->value = O_INCREF(value);

                DISPATCH;
            }
            TARGET_OP(NGBLV) {
                const auto flags = FETCH_F_DST(VariableFlags, instr);
                const auto value = ACCESS_REG_SRC(instr);
                const auto k_index = FETCH_IMM(instr);
                auto gbl_flags = (PropertyFlag) 0;

                if (ENUMBITMASK_ISTRUE(flags, VariableFlags::CONSTANT))
                    gbl_flags |= PropertyFlag::IS_CONSTANT;

                if (ENUMBITMASK_ISTRUE(flags, VariableFlags::PUBLIC))
                    gbl_flags |= PropertyFlag::IS_PUBLIC;

                if (!ContextDefine(fiber->context.context,
                                   (ORString *) code->unknown_symbols->objects[k_index],
                                   (OObject *) value,
                                   gbl_flags)) {
                    // TODO: Error!
                }

                DISPATCH;
            }
            TARGET_OP(STGBL) {
                const auto value = ACCESS_REG_SRC(instr);
                const auto k_index = FETCH_IMM(instr);

                if (!ContextSet(fiber->context.context,
                                (ORString *) code->unknown_symbols->objects[k_index],
                                (OObject *) value)) {
                    // TODO: Error!
                }

                DISPATCH;
            }
            TARGET_OP(STGOFF) {
                const auto value = ACCESS_REG_SRC(instr);
                const auto slot = FETCH_IMM(instr);

                assert(module_slots != nullptr);

                *(module_slots + slot) = (OObject *) value;

                DISPATCH;
            }
            TARGET_OP(STRES) {
                if (fiber->IsPanicking()) {
                    result = fiber->GetDiscardPanic().release();

                    ACCESS_REG_DST(instr) = (PtrSize) ResultNew(fiber->isolate, result, false).get();
                } else {
                    result = (OObject *) ACCESS_REG_SRC(instr);

                    ACCESS_REG_DST(instr) = (PtrSize) ResultNew(fiber->isolate, result, true).get();
                }

                DISPATCH;
            }
            TARGET_OP(LDCLO) {
                const auto base = FETCH_R_DST(instr);
                const auto slot = ((short) FETCH_IMM(instr)) * (short) sizeof(void *);
                const auto value = (OObject *) this_func->closure;
                const auto target = (OObject **) (stack->stack + (REG_N(base) + slot));

                *target = value;

                DISPATCH;
            }
            TARGET_OP(LDGBL) {
                if (!LoadGlobal(fiber, FETCH_IMM(instr), *REGISTER_PTR(regs, FETCH_R_DST(instr))))
                    goto ERROR;

                DISPATCH;
            }
            TARGET_OP(LDGOFF) {
                const auto r_dest = FETCH_R_DST(instr);
                const auto slot = FETCH_IMM(instr);

                assert(module_slots != nullptr);

                REG_N(r_dest) = (PtrSize) *(module_slots + slot);

                DISPATCH;
            }
            TARGET_OP(SKLDR) {
                const auto base = FETCH_R_SRC(instr);
                auto slot = ((short) FETCH_IMM(instr)) * (short) sizeof(void *);

                ACCESS_REG_DST(instr) = *((PtrSize *) (stack->stack + (REG_N(base) + slot)));

                DISPATCH;
            }
            TARGET_OP(SKSTR) {
                const auto base = FETCH_R_DST(instr);
                auto slot = ((short) FETCH_IMM(instr)) * (short) sizeof(void *);
                auto value = (OObject *) ACCESS_REG_SRC(instr);

                const auto target = (OObject **) (stack->stack + (REG_N(base) + slot));

                *target = value;

                DISPATCH;
            }
            TARGET_OP(PUSH) {
                auto value = (OObject *) ACCESS_REG_SRC(instr);

                if (!stack->Check(fiber->isolate, regs->SP.reg, sizeof(void *)))
                    goto ERROR;

                *ACCESS_STACK_SP(0) = (PtrSize) value;
                REG_SP += sizeof(void *);

                DISPATCH;
            }
            TARGET_OP(POP) {
                const auto target = (OObject **) LOAD_FROM_STACK;
                auto value = *target;

                *target = nullptr;

                REG_SP -= sizeof(void *);

                ACCESS_REG_DST(instr) = (PtrSize) value;

                DISPATCH;
            }
            TARGET_OP(POPN) {
                REG_SP -= FETCH_IMM(instr) * sizeof(void *);

                DISPATCH;
            }
            TARGET_OP(CLONEW) {
                const auto slots = instr & 0xFFFF;

                auto closure = ClosureNew(fiber->isolate, this_func->closure, slots);
                if (!closure)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) closure.get();

                DISPATCH;
            }
            TARGET_OP(CLOLDR) {
                const auto depth = FETCH_R_SRC(instr);
                const auto index = FETCH_IMM(instr);

                auto *closure = *(Closure **) (stack->stack + regs->BP.reg + (code->vars_count * sizeof(void *)));

                ACCESS_REG_DST(instr) = (PtrSize) ClosureGet(closure, depth, index).get();

                DISPATCH;
            }
            TARGET_OP(CLOSTR) {
                const auto depth = FETCH_R_DST(instr);
                const auto index = FETCH_IMM(instr);

                auto *closure = *(Closure **) (stack->stack + regs->BP.reg + (code->vars_count * sizeof(void *)));

                ClosureSet(closure, depth, index, (OObject *) ACCESS_REG_SRC(instr));

                DISPATCH;
            }
            TARGET_OP(CHRCV) {
                auto *channel = (Channel *) REG_N(FETCH_R_SRC(instr));

                // The Try variant never enqueues the fiber on the receiver queue,
                // inside a synchronous re-entry the enqueue could not be undone.
                const auto status = barrier == 0
                                        ? ChannelRecv(channel, result)
                                        : ChannelTryRecv(channel, result);

                if (status == ChannelRecvStatus::BLOCKED) {
                    fiber->state = FiberState::SUSPENDED_RETRY;

                    return nullptr;
                }

                if (status == ChannelRecvStatus::EMPTY) {
                    ErrorSet(fiber->isolate,
                             RuntimeError::Details[RuntimeError::Reason::ID],
                             nullptr,
                             RuntimeError::Details[RuntimeError::Reason::SUSPEND_IN_SYNC_CALL],
                             "block receiving from a channel");

                    goto ERROR;
                }

                if (status == ChannelRecvStatus::CLOSED)
                    ACCESS_REG_DST(instr) = (PtrSize) kOddBallNIL;
                else
                    ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(CHSND) {
                ChannelSendStatus status;

                auto *channel = (Channel *) REG_N(FETCH_R_DST(instr));
                auto *value = (OObject *) REG_N(FETCH_R_SRC(instr));

                // The Try variant never enqueues the fiber on the sender queue,
                // inside a synchronous re-entry the enqueue could not be undone.
                const auto sent = barrier == 0
                                      ? ChannelSend(fiber->isolate, channel, value, status)
                                      : ChannelTrySend(fiber->isolate, channel, value, status);

                if (!sent)
                    goto ERROR;

                if (status == ChannelSendStatus::BLOCKED) {
                    fiber->state = FiberState::SUSPENDED_RETRY;

                    return nullptr;
                }

                if (status == ChannelSendStatus::FULL) {
                    ErrorSet(fiber->isolate,
                             RuntimeError::Details[RuntimeError::Reason::ID],
                             nullptr,
                             RuntimeError::Details[RuntimeError::Reason::SUSPEND_IN_SYNC_CALL],
                             "block sending to a channel");

                    goto ERROR;
                }

                DISPATCH;
            }
            TARGET_OP(ALLOCA) {
                const auto flags = (AllocaFlags) ((instr >> 16) & 0xFu);
                const auto size = FETCH_IMM(instr) * sizeof(void *);

                if (stack->Check(fiber->isolate, regs->SP.reg, size)) {
                    if (flags == AllocaFlags::ZERO_INIT)
                        memory::MemoryZero(stack->stack + regs->SP.reg, size);

                    regs->SP.reg += size;

                    DISPATCH;
                }

                // TODO: ERROR!

                DISPATCH;
            }
            TARGET_OP(LDFUNC) {
                const auto flags = (LoadFuncFlags) (instr & 0xFF);
                const auto clazz = (TypeInfo *) REG_N((instr >> 8) & 0xF);

                Closure *closure = nullptr;
                Tuple *defs = nullptr;

                if (ENUMBITMASK_ISTRUE(flags, LoadFuncFlags::CLOSURE))
                    closure = *(Closure **) (stack->stack + regs->BP.reg + (code->vars_count * sizeof(void *)));

                if (ENUMBITMASK_ISTRUE(flags, LoadFuncFlags::NPARAMS))
                    defs = (Tuple *) REG_N(FETCH_R_RSRC(instr));

                auto func = FunctionNew((Code *) ACCESS_REG_SRC(instr), closure, defs, flags);
                if (!func)
                    goto ERROR;

                if (func->shared->IsMethod())
                    func->shared->owner_type = clazz;
                else if (this_func != nullptr)
                    func->shared->owner_type = this_func->shared->owner_type;

                ACCESS_REG_DST(instr) = (PtrSize) func.get();

                DISPATCH;
            }
            TARGET_OP(LDMOD) {
                src = FETCH_R_SRC(instr);

                // Gated before import::Import: a BLOCKED outcome registers the fiber as a
                // module-entry waiter (or spawns an executor) deep inside the importer,
                // with no way to cancel. Rejecting even already-loaded modules keeps the
                // behavior deterministic instead of dependent on load timing.
                if (barrier != 0) {
                    ErrorSet(fiber->isolate,
                             RuntimeError::Details[RuntimeError::Reason::ID],
                             nullptr,
                             RuntimeError::Details[RuntimeError::Reason::SUSPEND_IN_SYNC_CALL],
                             "import a module");

                    goto ERROR;
                }

                auto status = import::Import(fiber->isolate, (ORString *) REG_N(src), fiber->context.module,
                                             (Module *&) result);

                if (status == import::ImportStatus::BLOCKED) {
                    fiber->state = FiberState::SUSPENDED_RETRY;

                    return nullptr;
                }

                if (status == import::ImportStatus::ERROR)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(LDNAT) {
                const auto imm = FETCH_IMM(instr);

                auto sym = fiber->isolate->loader_->Load(code->native.bindings + imm);
                if (!sym)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) sym.get();

                DISPATCH;
            }
            TARGET_OP(NDICT) {
                // const auto imm = FETCH_IMM(instr);

                auto dict = DictNew(fiber->isolate);
                if (!dict)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) dict.get();

                DISPATCH;
            }
            TARGET_OP(NERROR) {
                const auto kind = (Atom *) ACCESS_REG_SRC(instr);
                const auto reason = (ORString *) REG_N(FETCH_R_RSRC(instr));
                const auto details = (OObject *) REG_N(((instr >> 8) & 0xFu));

                const auto err = ErrorNew(fiber->isolate, kind, reason, details);

                ACCESS_REG_DST(instr) = (PtrSize) err.get();

                DISPATCH;
            }
            TARGET_OP(NLIST) {
                const auto imm = FETCH_IMM(instr);

                auto list = ListNew(fiber->isolate, imm);
                if (!list)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) list.get();

                DISPATCH;
            }
            TARGET_OP(NSET) {
                dst = FETCH_R_DST(instr);
                const auto imm = FETCH_IMM(instr);

                auto set = SetNew(fiber->isolate, imm);
                if (!set)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) set.get();

                DISPATCH;
            }
            TARGET_OP(NTUPLE) {
                const auto imm = FETCH_IMM(instr);

                auto tuple = TupleNew(fiber->isolate, imm);
                if (!tuple)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) tuple.get();

                DISPATCH;
            }
            TARGET_OP(ADDELEM) {
                auto *obj = (OObject *) ACCESS_REG_DST(instr);
                auto *value = (OObject *) ACCESS_REG_SRC(instr);

                assert(O_IS_OBJECT(obj));

                if (O_IS_TYPE(obj, InstanceType::DICT)) {
                    if (!DictInsert((Dict *) obj, value, (OObject *) REG_N(FETCH_R_RSRC(instr))))
                        goto ERROR;
                } else if (O_IS_TYPE(obj, InstanceType::LIST))
                    ListAppend((List *) obj, value);
                else if (O_IS_TYPE(obj, InstanceType::TUPLE))
                    TupleAppend((Tuple *) obj, value);
                else if (O_IS_TYPE(obj, InstanceType::SET))
                    SetAdd((Set *) obj, value);
                else
                    assert(false);

                DISPATCH;
            }
            TARGET_OP(LDIDX) {
                if (!LoadFromIndex(fiber,
                                   (OObject *) REG_N(FETCH_R_SRC(instr)),
                                   (OObject *) REG_N(FETCH_R_RSRC(instr)),
                                   *REGISTER_PTR(regs, FETCH_R_DST(instr))))
                    goto ERROR;

                DISPATCH;
            }
            TARGET_OP(STIDX) {
                if (!StoreToIndex(fiber,
                                  (OObject *) REG_N(FETCH_R_DST(instr)),
                                  (OObject *) REG_N(FETCH_R_SRC(instr)),
                                  (OObject *) REG_N(FETCH_R_RSRC(instr))))
                    goto ERROR;


                DISPATCH;
            }
            TARGET_OP(LDSBSCR) {
                if (!LoadFromSlice(fiber,
                                   (OObject *) REG_N(FETCH_R_SRC(instr)),
                                   (OObject *) REG_N(FETCH_R_RSRC(instr)),
                                   (OObject *) REG_N(((instr >> 8) & 0xFu)),
                                   (OObject *) REG_N(((instr >> 4) & 0xFu)),
                                   *REGISTER_PTR(regs, FETCH_R_DST(instr))))
                    goto ERROR;

                DISPATCH;
            }
            TARGET_OP(LDOBJP) {
                const auto obj = (OObject *) ACCESS_REG_SRC(instr);
                const auto flags = (LoadObjectPropFlags) FETCH_R_RSRC(instr);
                const auto offset = instr & 0xFFF;

                // Fast path
                if (((int) flags & 1) == (int) LoadObjectPropFlags::INLINE) {
                    auto *slot = O_SLOT(obj, this_func->shared->owner_type);

                    ACCESS_REG_DST(instr) = (PtrSize) slot[offset];

                    DISPATCH;
                }

                if (!LoadFromObjectProp(fiber, this_func, obj, flags, offset, &result))
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) result;

                DISPATCH;
            }
            TARGET_OP(STOBJP) {
                const auto obj = (OObject *) ACCESS_REG_DST(instr);
                const auto value = (OObject *) ACCESS_REG_SRC(instr);
                const auto flags = (LoadObjectPropFlags) FETCH_R_RSRC(instr);
                const auto offset = instr & 0xFFF;

                // Fast path
                if (flags == LoadObjectPropFlags::INLINE) {
                    auto *slot = O_SLOT(obj, this_func->shared->owner_type);

                    slot[offset] = value;

                    DISPATCH;
                }

                if (!StoreToObjectProp(fiber, this_func, obj, value, flags, offset))
                    goto ERROR;

                DISPATCH;
            }
            TARGET_OP(MKCLZ) {
                const auto flags = FETCH_F_SRC(ClassFlags, instr);
                const auto impls = FETCH_IMM(instr);

                auto clazz = ClassTypeNew(code,
                                          flags == ClassFlags::EXTEND
                                              ? (TypeInfo *) *ACCESS_STACK_SP(-((impls+1) * sizeof(void*)))
                                              : nullptr,
                                          (TypeInfo **) ACCESS_STACK_SP(-(impls * sizeof(void*))),
                                          impls);
                if (!clazz)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) clazz.get();

                DISPATCH;
            }
            TARGET_OP(MKMETH) {
                auto *tp = (TypeInfo *) REG_N(FETCH_R_RSRC(instr));
                auto *value = (OObject *) REG_N(FETCH_R_SRC(instr));

                // Anything but an Orbit function (a plain value, a type, a native function) is installed as it is
                if (!O_IS_OBJECT(value)
                    || !O_IS_TYPE(value, InstanceType::FUNCTION)
                    || !((Function *) value)->shared->IsInterpreted()) {
                    ACCESS_REG_DST(instr) = (PtrSize) value;

                    DISPATCH;
                }

                auto *target = (Function *) value;

                // A method (not one promoted by an earlier MKMETH, which is a plain function underneath)
                if (target->shared->IsMethod() && !target->shared->IsPromoted()) {
                    const auto *owner = target->shared->owner_type;

                    // Its self is already bound by currying, or it belongs to this class or to a superclass:
                    // it is a method of this class as it is
                    if ((target->currying != nullptr && target->currying->length > 0) || IsTypeExtends(tp, owner)) {
                        ACCESS_REG_DST(instr) = (PtrSize) value;

                        DISPATCH;
                    }

                    // A method of an unrelated class, still waiting for its own self
                    ErrorSet(fiber->isolate,
                             TypeError::Details[TypeError::Reason::ID],
                             nullptr,
                             TypeError::Details[TypeError::Reason::DECORATED_FOREIGN_METHOD],
                             tp->name,
                             owner != nullptr ? owner->name : "?");

                    goto ERROR;
                }

                auto func = FunctionNew(target);
                if (!func)
                    goto ERROR;

                func->shared->kind |= FunctionKind::METHOD | FunctionKind::PROMOTED;

                ACCESS_REG_DST(instr) = (PtrSize) func.get();

                DISPATCH;
            }
            TARGET_OP(MKTRT) {
                const auto impls = FETCH_IMM(instr);

                auto trait = TraitTypeNew(code, (TypeInfo **) ACCESS_STACK_SP(-(impls * sizeof(void*))), impls);
                if (!trait)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) trait.get();

                DISPATCH;
            }
            TARGET_OP(NOBJ) {
                auto *tp = (TypeInfo *) ACCESS_REG_SRC(instr);

                auto instance = ClassNew(tp);
                if (!instance)
                    goto ERROR;

                ACCESS_REG_DST(instr) = (PtrSize) instance.get();

                DISPATCH;
            }
            TARGET_OP(GITR) {
                dst = FETCH_R_DST(instr);

                if (!VMGetIter(fiber, (OObject *) ACCESS_REG_SRC(instr), REGISTER_PTR(regs, dst)))
                    goto ERROR;

                DISPATCH;
            }
            TARGET_OP(ITRNXT) {
                auto res = (CallResult) VMGetIterNext(fiber, (OObject *) ACCESS_REG_SRC(instr), &regs->RR.reg);
                if (res == CallResult::ERROR)
                    goto ERROR;
                if (res == CallResult::CONTINUE)
                    goto BEGIN;
                if (res == CallResult::EXHAUST) {
                    JMP_TO(FETCH_IMM(instr));

                    continue;
                }

                DISPATCH;
            }
            TARGET_OP(JEN) {
                const auto offset = instr & 0xFFFFF;

                if (REG_N(FETCH_J_SRC(instr)) == (PtrSize) kOddBallNIL) {
                    JMP_TO(offset);

                    continue;
                }

                DISPATCH;
            }
            TARGET_OP(JERR) {
                const auto offset = instr & 0xFFFFF;

                auto *ec = ExContextGet(fiber->vm.stack.stack, regs->CP.reg);
                auto *e_key = (Atom *) REG_N(FETCH_J_SRC(instr));

                if (e_key == nullptr || ((Error *) fiber->panic.current_->error)->kind == e_key) {
                    // Store error in current exception context
                    ec->ret_value = (PtrSize) fiber->GetDiscardPanic().release();

                    // Mark catch handler as consumed
                    ec->catch_off = 0;

                    JMP_TO(offset);

                    continue;
                }

                DISPATCH;
            }
            TARGET_OP(JEXH) {
                const auto offset = instr & 0xFFFFF;

                result = (OObject *) REG_N(FETCH_J_SRC(instr));

                if (O_IS_TYPE(result, InstanceType::GENERATOR)
                    && ((Generator *) result)->state == GeneratorState::EXHAUSTED) {
                    JMP_TO(offset);

                    continue;
                }

                DISPATCH;
            }
            TARGET_OP(JF) {
                const auto offset = instr & 0xFFFFF;

                if (!IsTrue((OObject *) REG_N(FETCH_J_SRC(instr)))) {
                    JMP_TO(offset);

                    continue;
                }

                DISPATCH;
            }
            TARGET_OP(JT) {
                const auto offset = instr & 0xFFFFF;

                if (IsTrue((OObject *) REG_N(FETCH_J_SRC(instr)))) {
                    JMP_TO(offset);

                    continue;
                }

                DISPATCH;
            }
            TARGET_OP(JMP) {
                const auto offset = instr & 0xFFFFFFu;

                CHECK_PREEMPT;

                JMP_TO(offset);

                continue;
            }
            TARGET_OP(SYNC_ENTER) {
                result = (OObject *) ACCESS_REG_SRC(instr);

                if (!O_IS_OBJECT(result)) {
                    ErrorSetWithObjType(fiber->isolate,
                                        TypeError::Details[TypeError::Reason::ID],
                                        TypeError::Details[TypeError::Reason::NON_SYNCHRONIZABLE],
                                        nullptr,
                                        result);
                    goto ERROR;
                }

                // can_block == false keeps a contended acquire from enqueuing the fiber
                // on the monitor queue — inside a synchronous re-entry the wakeup could
                // not be undone. Uncontended (and recursive) acquires still succeed.
                const auto res = MonitorAcquire(fiber, result, barrier == 0);
                if (res < 0)
                    goto ERROR;

                if (res == 0) {
                    if (barrier != 0) {
                        ErrorSet(fiber->isolate,
                                 RuntimeError::Details[RuntimeError::Reason::ID],
                                 nullptr,
                                 RuntimeError::Details[RuntimeError::Reason::SUSPEND_IN_SYNC_CALL],
                                 "wait for a contended sync object");

                        goto ERROR;
                    }

                    fiber->state = FiberState::SUSPENDED_RETRY;
                    return nullptr;
                }

                DISPATCH;
            }
            TARGET_OP(SYNC_EXIT) {
                MonitorRelease((OObject *) ACCESS_REG_SRC(instr));

                DISPATCH;
            }
            TARGET_OP(TBGIN) {
                const auto catch_off = (instr & 0x3FFFFu);
                const auto slot = ((instr >> 18) & 0x3Fu) * sizeof(void *);

                const auto location = stack->stack + (regs->BP.reg + slot);
                const auto ctx = new(location)ExceptionContext(regs->CP.reg,
                                                               regs->BP.reg,
                                                               catch_off);

                regs->CP.reg = ctx->GetOffset(fiber->vm.stack.stack);

                DISPATCH;
            }
            TARGET_OP(TEND) {
                const auto ctx = ExContextGet(fiber->vm.stack.stack, regs->CP.reg);

                if (ctx->info.HasHiddenPanic()) {
                    fiber->panic.current_->ShowPanic();
                    ctx->info.ClearHiddenPanic();
                }

                if (fiber->IsPanicking()) {
                    ReleaseExceptionContext(fiber, regs);

                    goto ERROR;
                }

                const auto action = (PendingAction) ctx->info.action();

                if (action == PendingAction::RETURN) {
                    auto *outer = ExContextGet(fiber->vm.stack.stack, ctx->info.prev());
                    if (outer != nullptr && outer->key == regs->BP.reg) {
                        if (regs->IP.reg < (PtrSize) code->m_code + outer->finally_off) {
                            const auto value = ctx->ret_value;

                            ReleaseExceptionContext(fiber, regs);

                            ExecuteCleanupForPC(&fiber->vm, &fiber->context);

                            outer->ret_value = value;
                            outer->info.SetAction((U32) PendingAction::RETURN);

                            JMP_TO(outer->finally_off);
                            goto BEGIN;
                        }

                        // The return leaves a finally run by a panic: the panic goes on
                        if (outer->info.HasHiddenPanic()) {
                            ReleaseExceptionContext(fiber, regs);
                            ReleaseExceptionContext(fiber, regs);

                            goto ERROR;
                        }
                    }

                    if (ExecDefer(fiber))
                        goto BEGIN;

                    REG_RR = ctx->ret_value;

                    ReleaseExceptionContext(fiber, regs);

                    Return(fiber, barrier);

                    if (regs->BP.reg < barrier)
                        return (OObject *) REG_RR;

                    goto BEGIN;
                }

                if (action != PendingAction::NONE) {
                    const U32 target = ctx->jump_target;

                    ReleaseExceptionContext(fiber, regs);

                    auto *outer = ExContextGet(fiber->vm.stack.stack, regs->CP.reg);
                    if (outer != nullptr && outer->key == regs->BP.reg) {
                        // Read before overwriting: an action already pending on the
                        // outer context means its finally is the block we are running
                        // inside, so jumping back to it would restart it forever.
                        const auto outer_pending = (PendingAction) outer->info.action();

                        outer->info.SetAction((U32) action);
                        outer->jump_target = target;

                        if (outer_pending == PendingAction::NONE) {
                            JMP_TO(outer->finally_off);

                            goto BEGIN;
                        }

                        DISPATCH;
                    }

                    JMP_TO(target);
                    goto BEGIN;
                }

                ReleaseExceptionContext(fiber, regs);

                DISPATCH;
            }
            TARGET_OP(TSFIN) {
                const auto offset = instr & 0xFFFFFFu;
                auto *ec = ExContextGet(fiber->vm.stack.stack, regs->CP.reg);

                ec->finally_off = offset;

                DISPATCH;
            }
            TARGET_OP(TSPA) {
                const auto action = (PendingAction) ((instr >> 22) & 0x3u);
                const auto offset = instr & 0x3FFFFu;

                src = ((instr >> 18) & 0xF);

                auto ctx = ExContextGet(fiber->vm.stack.stack, regs->CP.reg);

                ctx->info.SetAction((U32) action);
                ctx->jump_target = offset;

                if (action == PendingAction::RETURN)
                    ctx->ret_value = REG_N(src);

                DISPATCH;
            }
            TARGET_OP(LDEXC) {
                ACCESS_REG_DST(instr) = (ExContextGet(fiber->vm.stack.stack, regs->CP.reg))->ret_value;

                DISPATCH;
            }
            default:
                assert(false);
                DISPATCH;
        }

        NEXT_IP;
    }

ERROR:
    if (fiber->IsPanicking()) {
        auto *except = ExContextGet(fiber->vm.stack.stack, regs->CP.reg);
        while (except != nullptr && except->key == regs->BP.reg) {
            if (except->catch_off == 0 && except->finally_off == 0) {
                ReleaseExceptionContext(fiber, regs);

                except = ExContextGet(fiber->vm.stack.stack, regs->CP.reg);

                continue;
            }

            ExecuteCleanupForPC(&fiber->vm, &fiber->context);

            if (except->catch_off != 0) {
                JMP_TO(except->catch_off);
                except->catch_off = 0;

                goto CATCH_FINALLY;
            }

            JMP_TO(except->finally_off);
            except->finally_off = 0;

            fiber->panic.current_->HidePanic();
            except->info.MarkHiddenPanic();

            goto CATCH_FINALLY;
        }
    }

    if (UnwindStack(fiber, barrier))
        goto BEGIN;

    return (OObject *) regs->RR.reg;
}
