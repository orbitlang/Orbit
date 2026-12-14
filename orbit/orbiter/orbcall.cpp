// This source file is part of the Orbit project.
//
// Licensed under the Apache License v2.0

// Call binding
// ============
//
// A call reaches ArgumentBinder::Bind with the callee in a register, its positional arguments pushed on the VM
// stack (p_count of them) and, depending on the CallMode bits of the CALL/DEFER instruction, up to three more
// inputs in fixed registers:
//
//   r10  NARGS     a Dict of named arguments          f(x, c=9)
//   r11  REST_ARG  a List expanded into positionals   f(xs...)
//   r12  KW_ARG    a Dict of keyword arguments        f(x, *d)
//
// A register is read only when its bit is set: otherwise it holds whatever the register allocator left there.
//
// Bind turns these inputs into the frame layout the callee expects, all above base_sp (ArgsBaseSP()):
//
//   base_sp → [curried args][positional args][one slot per default][rest List]?[kwargs Dict]?   ← SP
//
// stack_args counts the positional and default slots only. The rest List is pushed only for a variadic
// function, the kwargs Dict only for one taking *kwargs, and neither is counted: the region is popped by going
// back to base_sp.
//
// Steps, in order:
//
//  1. Resolve the callee: a type object is called through its constructor (ResolveCallable).
//  2. Receiver: a selector call (CallMode::METHOD) pushes its base as self. The slot is dropped when the callee is
//     not a method, or when the base is a type used as a selector (`Type.method(obj)`). A method checks its
//     receiver in every call mode (CheckReceiver), wherever self comes from: currying, the selector, the first
//     positional, or the first element of the rest List.
//  3. Arity. The arity counts the required parameters only: a parameter with a default is never filled by
//     position, only by name (NARGS) or by a key of the kwargs Dict.
//       - Too few arguments, counting the curried ones and the rest List: the call is a partial application
//         (CreateCurrying, below), unless the callee is a constructor (`init` cannot be curried).
//       - A rest List first fills the missing required parameters; what is left goes to the variadic
//         parameter, or is an error when there is none.
//       - Extra positionals go into the rest List of a variadic function, or are an error.
//  4. Curried arguments are inserted in front of the call's own (LoadCurrying).
//  5. Defaults (ExpandDefaultArgs): each default slot gets, by priority, the value this call gives for it (a key
//     of its kwargs Dict, then a named argument), then the value bound by earlier curried calls (c_defaults),
//     then the declared default.
//  6. The rest List and the kwargs Dict are pushed when the function declares them, empty when the call gives
//     none (FinalizeRestArgs, FinalizeKwargs). The kwargs Dict a curried function kept is pushed as a copy,
//     merged with the call's own: the callee may change it, the curried function must not see that.
//
// A named argument must name a parameter with a default, and *kwargs need a *kwargs parameter: anything else is
// a TypeError, in a full call as in a curried one. A key of the kwargs Dict that names a default binds it and
// also stays in the Dict; the other keys only go to the Dict.
//
// Currying (partial application)
// ------------------------------
//
// A call with fewer arguments than the arity does not run the function: it returns a new Function sharing the
// same FuncShared and closure, which keeps what the call gave:
//
//   currying    Tuple   the positional arguments kept so far, followed by this call's
//   c_defaults  Tuple   a copy of the defaults (name/value pairs) kept so far, with the values this call gives
//                       by name, then by a key of its kwargs Dict
//   c_kwargs    Dict    a copy of the kwargs Dict kept so far, updated with this call's
//
// Each curried call builds on what the previous one kept, so a chain adds up: g(c=9)(1)(2) == g(1, 2, c=9).
// Nothing kept is changed afterwards, so the clone made when a curried function becomes a method shares the
// three fields with the original.
//
// Precedence: the last value given for a name wins. A later call's named argument or keyword overrides what an
// earlier curried call bound, which overrides the declared default. Within one call, the kwargs Dict wins over
// a named argument:
//
//   func m(a, b=5)            m(b=23)(1, b=24)           →  b == 24
//   func h(a, b, c=5, *kw)    h(1, 2, c=9, *{"c": 7})    →  c == 7
//
// This is what makes a decorator configured once and applied many times work: `by7 := times(n=7)` is curried
// waiting for the function, and `@[by7]` calls times(f, n=7).

#include <shared_mutex>

#include <orbit/orbiter/datatype/error.h>
#include <orbit/orbiter/datatype/errors.h>

#include <orbit/orbiter/fiber.h>

#include <orbit/orbiter/orbcall.h>

using namespace orbiter;
using namespace orbiter::datatype;

/// Raise a TypeError; `args` fill the reason's format placeholders.
template<typename... Args>
static void SetTypeError(Isolate *isolate, const TypeError::Reason reason, Args... args) {
    ErrorSet(isolate,
             TypeError::Details[TypeError::Reason::ID],
             nullptr,
             TypeError::Details[reason],
             args...);
}

/// Raise a TypeError whose message names the type of the offending object.
static void SetTypeErrorWithObj(Isolate *isolate, const TypeError::Reason reason, const OObject *target) {
    ErrorSetWithObjType(isolate,
                        TypeError::Details[TypeError::Reason::ID],
                        TypeError::Details[reason],
                        nullptr,
                        target);
}

/// Whether `object` is a type object that cannot be self for a method of `owner`. A type object reaches its own
/// class through its supertypes, yet it is not an instance of it: it is self only for a method of a metatype (`Type`,
/// or `Class` for classes).
static bool IsTypeNotSelf(const Isolate *isolate, const OObject *object, const TypeInfo *owner) {
    if (!O_IS_OBJECT(object) || O_GET_RC(object).IsInstance())
        return false;

    return owner != isolate->primitive[(int) InstanceType::TYPE] && owner != isolate->primitive[(int)
               InstanceType::CLASS];
}

/// Refuse a named argument that is not a parameter with a default: only those can be given by name. `defaults`
/// holds the name/value pairs of the defaults, nullptr for a function without any.
static bool CheckNamedArgs(Isolate *isolate, const Function *func, Dict *nargs, const Tuple *defaults) {
    if (defaults == nullptr) {
        SetTypeError(isolate, TypeError::Reason::NO_NAMED_ARGS, ORSTRING_TO_CSTR(func->shared->name));

        return false;
    }

    std::shared_lock lock(nargs->lock);

    for (const auto *cur = nargs->dict.iter_begin; cur != nullptr; cur = cur->iter_next) {
        bool found = false;

        for (MSize i = 0; i < defaults->length && !found; i += 2) {
            if (!EqualStrict(cur->key, defaults->objects[i], found))
                return false;
        }

        if (!found) {
            lock.unlock();

            SetTypeError(isolate,
                         TypeError::Reason::UNKNOWN_NAMED_ARG,
                         ORSTRING_TO_CSTR(func->shared->name),
                         ORSTRING_TO_CSTR((const ORString *) cur->key));

            return false;
        }
    }

    return true;
}

bool ArgumentBinder::CheckNames() const {
    if (this->call_mode_is_kwarg && !this->func->shared->IsKWargs()) {
        SetTypeError(this->fiber->isolate, TypeError::Reason::NO_KWARGS, ORSTRING_TO_CSTR(this->func->shared->name));

        return false;
    }

    // Currying copies the defaults but keeps their names: the declared ones are enough to check against
    return !this->call_mode_is_nargs
           || CheckNamedArgs(this->fiber->isolate, this->func, this->nargs, this->func->shared->defaults);
}

bool ArgumentBinder::CheckReceiver() const {
    const auto *shared = this->func->shared;

    if (!shared->IsMethod() || shared->IsPromoted())
        return true;

    // self is the first argument: bound by currying, pushed by a selector, passed first, or the first of a rest
    // list. A call with none of them binds only other arguments, and self is checked when a later call brings it
    OObject *receiver;

    if (this->func->currying != nullptr && this->func->currying->length > 0)
        receiver = this->func->currying->objects[0];
    else if (this->stack_args > 0)
        receiver = *this->ArgsBase();
    else if (this->call_mode_is_rest && this->rest->length > 0)
        receiver = this->rest->objects[0];
    else
        return true;

    if (!IsTypeNotSelf(this->fiber->isolate, receiver, shared->owner_type)
        && IsTypeExtends(GetTypeInfoFromObject(this->fiber->isolate, receiver), shared->owner_type))
        return true;

    SetTypeError(this->fiber->isolate,
                 TypeError::Reason::METHOD_RECEIVER,
                 shared->owner_type != nullptr ? shared->owner_type->name : "?");

    return false;
}

bool ArgumentBinder::CreateCurrying() const {
    const auto *defaults = this->Defaults();

    // The values this call gives by name go in a copy of the defaults, made at the first one found
    HTuple named_defaults;

    for (MSize i = 0; defaults != nullptr && i < defaults->length; i += 2) {
        HOObject value;

        if (!this->LookupNamed(defaults->objects[i], value))
            continue;

        if (!named_defaults) {
            named_defaults = TupleNew((OObject *) defaults);
            if (!named_defaults)
                return false;
        }

        named_defaults->objects[i + 1] = value.get();
    }

    HDict kwargs;

    if (this->call_mode_is_kwarg) {
        kwargs = this->CopyKwargs();
        if (!kwargs)
            return false;
    }

    const auto curried = FunctionNew(this->func,
                                     this->ArgsBase(),
                                     named_defaults ? named_defaults.get() : this->func->c_defaults,
                                     kwargs ? kwargs.get() : this->func->c_kwargs,
                                     this->stack_args);
    if (!curried)
        return false;

    this->fiber->vm.regs.RR.reg = (PtrSize) curried.get();
    this->fiber->vm.regs.SP.reg = this->base_sp;

    return true;
}

bool ArgumentBinder::EnsureStack() const {
    U32 stack_size_required = 0;

    if (this->func->shared->IsInterpreted())
        stack_size_required = kStackPrologueOffset
                              + (this->func->shared->code->stack_size * sizeof(void *))
                              + (2 * sizeof(void *));

    if (this->func->shared->HasDefaultArgs())
        stack_size_required += (this->func->shared->defaults->length / 2) * sizeof(void *);

    return this->fiber->vm.stack.Check(this->fiber->isolate, this->fiber->vm.regs.SP.reg, stack_size_required);
}

bool ArgumentBinder::FinalizeKwargs() const {
    if (!this->func->shared->IsKWargs())
        return true;

    // The call's own Dict goes as it is. One kept by currying goes as a copy: the callee may change it, the curried
    // function must not see that
    if (this->call_mode_is_kwarg && this->func->c_kwargs == nullptr) {
        this->fiber->vm.Push((OObject *) this->kwargs);

        return true;
    }

    const auto kwargs = this->CopyKwargs();
    if (!kwargs)
        return false;

    this->fiber->vm.Push((OObject *) kwargs.get());

    return true;
}

bool ArgumentBinder::FinalizeRestArgs() const {
    if (this->call_mode_is_rest) {
        this->fiber->vm.Push((OObject *) this->rest);

        return true;
    }

    if (this->func->shared->IsVariadic()) {
        const auto list = ListNew(this->fiber->isolate, 0);
        if (!list)
            return false;

        this->fiber->vm.Push((OObject *) list.get());
    }

    return true;
}

bool ArgumentBinder::LookupNamed(OObject *name, HOObject &out) const {
    // Within one call, a key of the kwargs Dict wins over a named argument
    if (this->call_mode_is_kwarg && DictLookup(this->kwargs, name, out) == LookupResult::OK)
        return true;

    return this->call_mode_is_nargs && DictLookup(this->nargs, name, out) == LookupResult::OK;
}

HDict ArgumentBinder::CopyKwargs() const {
    auto kwargs = this->func->c_kwargs != nullptr
                      ? DictNew((OObject *) this->func->c_kwargs)
                      : DictNew(this->fiber->isolate);

    if (kwargs && this->call_mode_is_kwarg && !DictUpdate(kwargs.get(), this->kwargs))
        return {};

    return kwargs;
}

void ArgumentBinder::DropReceiver() {
    const auto args = this->ArgsBase();

    for (auto i = 1; i < this->stack_args; i++)
        args[i - 1] = args[i];

    this->stack_args -= 1;
    this->fiber->vm.regs.SP.reg -= sizeof(void *);
}

void ArgumentBinder::ExpandDefaultArgs() {
    const auto *defaults = this->Defaults();
    if (defaults == nullptr)
        return;

    for (MSize i = 0; i < defaults->length; i += 2) {
        HOObject value;

        this->fiber->vm.Push(this->LookupNamed(defaults->objects[i], value) ? value.get() : defaults->objects[i + 1]);
    }

    this->stack_args += defaults->length / 2;
}

void ArgumentBinder::LoadCurrying() {
    const auto args = this->ArgsBase();

    const auto offset = this->func->currying->length;

    for (int i = this->stack_args - 1; i >= 0; i--)
        args[offset + i] = args[i];

    for (MSize i = 0; i < offset; i++)
        args[i] = this->func->currying->objects[i];

    this->stack_args += offset;
    this->fiber->vm.regs.SP.reg += offset * sizeof(void *);
}

CallResult ArgumentBinder::Bind(Fiber *fiber, Function *&func, const U16 p_count, const CallMode mode) {
    HList synthesized_rest;

    auto *callee = ResolveCallable(fiber->isolate, func);
    if (callee == nullptr) {
        fiber->vm.regs.SP.reg -= (p_count * sizeof(void *));

        return CallResult::ERROR;
    }

    func = callee;

    this->fiber = fiber;
    this->func = callee;
    this->nargs = (Dict *) fiber->vm.regs.r10.reg;
    this->rest = (List *) fiber->vm.regs.r11.reg;
    this->kwargs = (Dict *) fiber->vm.regs.r12.reg;
    this->stack_args = p_count;
    this->call_mode_is_kwarg = ENUMBITMASK_ISTRUE(mode, CallMode::KW_ARG);
    this->call_mode_is_nargs = ENUMBITMASK_ISTRUE(mode, CallMode::NARGS);
    this->call_mode_is_rest = ENUMBITMASK_ISTRUE(mode, CallMode::REST_ARG);

    const auto *shared = callee->shared;
    const MSize arity = shared->arity;
    const MSize rest_length = this->call_mode_is_rest ? this->rest->length : 0;

    // A selector call pushes its base as the receiver. A callee that is not a method takes none, and a type used as
    // selector is not a receiver either (`Type.method(obj)`, where obj is) unless the method belongs to a metatype:
    // then the slot is removed and the explicit arguments move down
    if (ENUMBITMASK_ISTRUE(mode, CallMode::METHOD)
        && (!shared->IsMethod() || IsTypeNotSelf(fiber->isolate, *this->ArgsBase(), shared->owner_type)))
        this->DropReceiver();

    // The bottom of the region the CALLEE owns, fixed before anything pushes: a receiver slot may already have been
    // removed above, and every later push happens above this point
    this->base_sp = fiber->vm.regs.SP.reg - (this->stack_args * sizeof(void *));

    // A method is checked in every call mode, before a partial application can bind its self
    if (!this->CheckReceiver())
        goto ERROR;

    if (!this->EnsureStack()) {
        ErrorSet(fiber->isolate,
                 MemoryError::Details[MemoryError::Reason::ID],
                 nullptr,
                 MemoryError::Details[MemoryError::Reason::STACK]);

        goto ERROR;
    }

    // Names and *kwargs are checked the same way whether the call runs the function or curries it
    if (!this->CheckNames())
        goto ERROR;

    {
        const MSize curried = callee->currying != nullptr ? callee->currying->length : 0;
        const MSize given = this->stack_args + curried;

        // Too few arguments, even counting the rest List: a partial application
        if (given + rest_length < arity) {
            if (shared->IsInit()) {
                SetTypeError(fiber->isolate, TypeError::Reason::INIT_NO_CURRY, shared->owner_type->name);

                goto ERROR;
            }

            if (!this->CreateCurrying())
                goto ERROR;

            return CallResult::DONE;
        }

        if (given + rest_length > arity && !shared->IsVariadic()) {
            SetTypeError(fiber->isolate,
                         TypeError::Reason::TOO_MANY_ARGS,
                         ORSTRING_TO_CSTR(shared->name),
                         (int) arity,
                         (int) (given + rest_length));

            goto ERROR;
        }

        if (curried > 0)
            this->LoadCurrying();

        // The rest List first fills the required parameters still missing
        const MSize from_rest = given < arity ? arity - given : 0;

        for (MSize i = 0; i < from_rest; i++)
            fiber->vm.Push(this->rest->objects[i]);

        this->stack_args += from_rest;

        // A variadic function gets a new List with the positional arguments beyond the arity, then what is left of
        // the rest List. Any other function has nothing left to take, and no rest slot is pushed for it
        if (shared->IsVariadic() && given + rest_length > arity) {
            const MSize excess_on_stack = given > arity ? given - arity : 0;

            synthesized_rest = ListNew(fiber->isolate, excess_on_stack + rest_length - from_rest);
            if (!synthesized_rest)
                goto ERROR;

            if (excess_on_stack > 0) {
                ListExtend(synthesized_rest.get(), this->StackTop(excess_on_stack), excess_on_stack);

                fiber->vm.regs.SP.reg -= excess_on_stack * sizeof(void *);
                this->stack_args -= excess_on_stack;
            }

            if (rest_length > from_rest)
                ListExtend(synthesized_rest.get(), this->rest->objects + from_rest, rest_length - from_rest);

            this->rest = synthesized_rest.get();
            this->call_mode_is_rest = true;
        } else
            this->call_mode_is_rest = false;
    }

    this->ExpandDefaultArgs();

    if (!this->FinalizeRestArgs())
        goto ERROR;

    if (!this->FinalizeKwargs())
        goto ERROR;

    return CallResult::OK;

ERROR:
    fiber->vm.regs.SP.reg = this->base_sp;

    return CallResult::ERROR;
}

Function *orbiter::ResolveCallable(Isolate *isolate, Function *func) {
    if (O_IS_OBJECT(func)) {
        if (O_IS_TYPE(func, InstanceType::FUNCTION))
            return func;

        // A type object is called through its constructor.
        if (O_IS_TYPE(func, InstanceType::TYPE) && ((TypeInfo *) func)->ctor != nullptr)
            return (Function *) ((TypeInfo *) func)->ctor;
    }

    SetTypeErrorWithObj(isolate, TypeError::Reason::NON_CALLABLE, (OObject *) func);

    return nullptr;
}
