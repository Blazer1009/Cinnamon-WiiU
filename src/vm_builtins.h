#pragma once

#include "vm.h"

typedef RValue (*BuiltinFunc)(VMContext* ctx, RValue* args, int32_t argCount);

void VMBuiltins_registerAll(void);
BuiltinFunc VMBuiltins_find(const char* name);
RValue VMBuiltins_getVariable(VMContext* ctx, const char* name, int32_t arrayIndex);
void VMBuiltins_setVariable(VMContext* ctx, const char* name, RValue val, int32_t arrayIndex);
// Resolved IDs are stable for the lifetime of a VM.
int32_t VMBuiltins_resolveVariable(const char* name);
RValue VMBuiltins_getVariableResolved(VMContext* ctx, const char* name, int32_t id, int32_t arrayIndex);
void VMBuiltins_setVariableResolved(VMContext* ctx, const char* name, int32_t id, RValue val, int32_t arrayIndex);
