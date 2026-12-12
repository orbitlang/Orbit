// This source file is part of the Orbit project.
//
// Licensed under the Apache License v2.0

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
/// holds the name/value pairs of the defaults.
static bool CheckNamedArgs(Isolate *isolate, const Function *func, Dict *nargs, const Tuple *defaults) {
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

bool ArgumentBinder::CreateCurrying() {
    HDict synthesized_kwargs;
    HTuple synthesized_defaults;

    if (this->call_mode_is_kwarg && !func->shared->IsKWargs()) {
        SetTypeError(this->fiber->isolate, TypeError::Reason::NO_KWARGS,
                     ORSTRING_TO_CSTR(this->func->shared->name));

        return false;
    }

    if (this->func->shared->HasDefaultArgs()) {
        auto *defaults = this->func->shared->defaults;
        if (this->func->c_defaults != nullptr)
            defaults = this->func->c_defaults;

        if (this->call_mode_is_nargs && !CheckNamedArgs(this->fiber->isolate, this->func, this->nargs, defaults))
            return false;

        bool has_valid_defaults = false;

        if (this->call_mode_is_nargs) {
            for (MSize i = 0; i < defaults->length; i += 2) {
                if (DictContains(this->nargs, defaults->objects[i]) == LookupResult::OK) {
                    has_valid_defaults = true;

                    break;
                }
            }
        }

        if (!has_valid_defaults && this->call_mode_is_kwarg && this->func->shared->IsKWargs()) {
            for (MSize i = 0; i < defaults->length; i += 2) {
                if (DictContains(this->kwargs, defaults->objects[i]) == LookupResult::OK) {
                    has_valid_defaults = true;

                    break;
                }
            }
        }

        if (has_valid_defaults) {
            synthesized_defaults = TupleNew((OObject *) defaults);
            if (!synthesized_defaults)
                return false;

            if (this->call_mode_is_nargs) {
                for (MSize i = 0; i < synthesized_defaults->length; i += 2) {
                    HOObject value;
                    if (DictLookup(this->nargs, synthesized_defaults->objects[i], value) == LookupResult::OK)
                        synthesized_defaults->objects[i + 1] = value.get();
                }
            }

            if (this->call_mode_is_kwarg && this->func->shared->IsKWargs()) {
                for (MSize i = 0; i < synthesized_defaults->length; i += 2) {
                    HOObject value;
                    if (DictLookup(this->kwargs, synthesized_defaults->objects[i], value) == LookupResult::OK)
                        synthesized_defaults->objects[i + 1] = value.get();
                }
            }
        }
    } else {
        if (this->call_mode_is_nargs) {
            SetTypeError(this->fiber->isolate,
                         TypeError::Reason::NO_NAMED_ARGS,
                         ORSTRING_TO_CSTR(this->func->shared->name));

            return false;
        }
    }

    if (this->call_mode_is_kwarg) {
        if (func->c_kwargs != nullptr) {
            synthesized_kwargs = DictNew((OObject *) func->c_kwargs);
            if (!synthesized_kwargs)
                return false;

            if (!DictUpdate(synthesized_kwargs.get(), this->kwargs))
                return false;
        } else {
            synthesized_kwargs = DictNew((OObject *) this->kwargs);
            if (!synthesized_kwargs)
                return false;
        }
    }

    this->fiber->vm.regs.RR.reg = (PtrSize) FunctionNew(this->func,
                                                        this->ArgsBase(),
                                                        synthesized_defaults
                                                            ? synthesized_defaults.get()
                                                            : func->c_defaults,
                                                        synthesized_kwargs
                                                            ? synthesized_kwargs.get()
                                                            : func->c_kwargs,
                                                        this->stack_args).get();

    this->fiber->vm.regs.SP.reg -= this->StackArgsBytes();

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

bool ArgumentBinder::ExpandDefaultArgs() {
    if (!this->func->shared->HasDefaultArgs()) {
        if (this->call_mode_is_nargs) {
            SetTypeError(this->fiber->isolate,
                         TypeError::Reason::NO_NAMED_ARGS,
                         ORSTRING_TO_CSTR(this->func->shared->name));

            return false;
        }

        return true;
    }

    const auto defaults = this->func->c_defaults != nullptr ? this->func->c_defaults : this->func->shared->defaults;

    if (this->call_mode_is_nargs && !CheckNamedArgs(this->fiber->isolate, this->func, this->nargs, defaults))
        return false;

    for (MSize i = 0; i < defaults->length; i += 2) {
        HOObject out;

        this->stack_args += 1;

        if (this->call_mode_is_kwarg && DictLookup(this->kwargs, defaults->objects[i], out) == LookupResult::OK) {
            this->fiber->vm.Push(out.get());

            continue;
        }

        if (this->call_mode_is_nargs && DictLookup(this->nargs, defaults->objects[i], out) == LookupResult::OK) {
            this->fiber->vm.Push(out.get());

            continue;
        }

        // Push default
        this->fiber->vm.Push(defaults->objects[i + 1]);
    }

    return true;
}

bool ArgumentBinder::FinalizeKwargs() {
    if (!this->func->shared->IsKWargs()) {
        if (this->call_mode_is_kwarg) {
            SetTypeError(this->fiber->isolate, TypeError::Reason::NO_KWARGS,
                         ORSTRING_TO_CSTR(this->func->shared->name));

            return false;
        }

        return true;
    }

    HDict synthesized_kwargs;
    if (this->func->c_kwargs != nullptr) {
        // A copy: the callee may change its kwargs, the curried function must not see it
        synthesized_kwargs = DictNew((OObject *) this->func->c_kwargs);
        if (!synthesized_kwargs)
            return false;

        if (this->call_mode_is_kwarg && !DictUpdate(synthesized_kwargs.get(), this->kwargs))
            return false;
    } else if (this->call_mode_is_kwarg) {
        this->fiber->vm.Push((OObject *) this->kwargs);

        return true;
    } else {
        synthesized_kwargs = DictNew(this->fiber->isolate);
        if (!synthesized_kwargs)
            return false;
    }

    this->fiber->vm.Push((OObject *) synthesized_kwargs.get());

    return true;
}

bool ArgumentBinder::FinalizeRestArgs() {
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

void ArgumentBinder::DropReceiver() {
    const auto args = this->ArgsBase();

    for (auto i = 1; i < this->stack_args; i++)
        args[i - 1] = args[i];

    this->stack_args -= 1;
    this->fiber->vm.regs.SP.reg -= sizeof(void *);
}

void ArgumentBinder::LoadCurrying() {
    const auto args = this->ArgsBase();

    const auto offset = this->func->currying->length;

    for (auto i = (int) this->stack_args - 1; i >= 0; i--)
        args[offset + i] = args[i];

    for (MSize i = 0; i < this->func->currying->length; i++)
        args[i] = this->func->currying->objects[i];

    this->stack_args += this->func->currying->length;
    this->fiber->vm.regs.SP.reg += (offset * sizeof(void *));
}

CallResult ArgumentBinder::Bind(Fiber *fiber, Function *&func, const U16 p_count, const CallMode mode) {
    HList synthesized_rest;

    bool rest_edited = false;
    bool currying_pushed = false;

    auto total_args = p_count;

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

    // A selector call pushes its base as the receiver. A callee that is not a method takes none, and a type used as
    // selector is not a receiver either (`Type.method(obj)`, where obj is) unless the method belongs to a metatype:
    // then the slot is removed and the explicit arguments move down
    if (ENUMBITMASK_ISTRUE(mode, CallMode::METHOD)
        && (!this->func->shared->IsMethod()
            || IsTypeNotSelf(fiber->isolate, *this->ArgsBase(), this->func->shared->owner_type)))
        this->DropReceiver();

    // A method is checked in every call mode, before a partial application can bind its self
    if (!this->CheckReceiver()) {
        fiber->vm.regs.SP.reg -= (this->stack_args * sizeof(void *));

        return CallResult::ERROR;
    }

    // The bottom of the region the CALLEE owns, fixed before anything pushes:
    // a receiver slot may already have been removed above, and every later
    // push happens above this point.
    this->base_sp = fiber->vm.regs.SP.reg - (this->stack_args * sizeof(void *));

    if (!this->EnsureStack()) {
        ErrorSet(fiber->isolate,
                 MemoryError::Details[MemoryError::Reason::ID],
                 nullptr,
                 MemoryError::Details[MemoryError::Reason::STACK]);

        goto ERROR;
    }

    total_args = this->stack_args;
    if (this->func->currying != nullptr)
        total_args += this->func->currying->length;

    if (total_args < this->func->shared->arity) {
        const MSize args_diff = this->func->shared->arity - total_args;

        if (!this->call_mode_is_rest || this->rest->length < args_diff) {
            if (this->func->shared->IsInit()) {
                SetTypeError(fiber->isolate,
                             TypeError::Reason::INIT_NO_CURRY,
                             this->func->shared->owner_type->name);

                goto ERROR;
            }

            if (!this->CreateCurrying())
                goto ERROR;

            return CallResult::DONE;
        }

        if (!this->func->shared->IsVariadic() && this->rest->length > args_diff) {
            SetTypeError(fiber->isolate,
                         TypeError::Reason::TOO_MANY_ARGS,
                         ORSTRING_TO_CSTR(this->func->shared->name),
                         (int) this->func->shared->arity,
                         (int) (this->stack_args + this->rest->length));

            goto ERROR;
        }

        if (this->func->currying != nullptr) {
            this->LoadCurrying();

            currying_pushed = true;
        }

        for (MSize i = 0; i < args_diff; i++) {
            fiber->vm.Push(this->rest->objects[i]);

            this->stack_args += 1;
        }

        if (this->func->shared->IsVariadic()) {
            synthesized_rest = ListNew(fiber->isolate, this->rest->length - args_diff);
            if (!synthesized_rest)
                goto ERROR;

            ListExtend(synthesized_rest.get(), this->rest->objects + args_diff, this->rest->length - args_diff);

            this->rest = synthesized_rest.get();

            rest_edited = true;
        } else {
            // The list was fully consumed into the declared parameters (reaching
            // here means rest->length == args_diff: a shorter list took the
            // currying path above, a longer one already errored) and there is no
            // variadic parameter to receive a remainder. Clearing the flag stops
            // FinalizeRestArgs from pushing the spent list a second time, which
            // would both misbind the callee and leave SP off by one slot, since
            // that push is not counted in stack_args.
            this->call_mode_is_rest = false;
        }
    }

    if (!currying_pushed && this->func->currying != nullptr)
        this->LoadCurrying();

    if (this->call_mode_is_rest)
        total_args += this->rest->length;

    if (total_args > this->func->shared->arity) {
        if (!this->func->shared->IsVariadic()) {
            SetTypeError(fiber->isolate,
                         TypeError::Reason::TOO_MANY_ARGS,
                         ORSTRING_TO_CSTR(this->func->shared->name),
                         (int) this->func->shared->arity,
                         (int) total_args);

            goto ERROR;
        }

        if (!rest_edited) {
            const auto excess_on_stack = this->stack_args > this->func->shared->arity
                                             ? this->stack_args - this->func->shared->arity
                                             : 0;

            const auto rest_len = this->call_mode_is_rest ? this->rest->length : 0;

            synthesized_rest = ListNew(fiber->isolate, excess_on_stack + rest_len);
            if (!synthesized_rest)
                goto ERROR;

            if (excess_on_stack > 0) {
                ListExtend(synthesized_rest.get(), this->StackTop(excess_on_stack), excess_on_stack);

                this->fiber->vm.regs.SP.reg -= excess_on_stack * sizeof(void *);
                this->stack_args -= excess_on_stack;
            }

            if (this->call_mode_is_rest)
                ListExtend(synthesized_rest.get(), (OObject *) this->rest);

            this->rest = synthesized_rest.get();
        }

        this->call_mode_is_rest = true;
    }

    if (!this->ExpandDefaultArgs())
        goto ERROR;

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
