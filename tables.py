"""Bind every 2.0 entry through a typed exception boundary."""
from pathlib import Path
import re

slots = {}
for layer in ('translate','winsys'):
    code = Path(f'tritonDdiGen_{layer}.c').read_text()
    body = code.split('tritonFillWDDM2_0DeviceFuncs',1)[1].split('}',1)[0]
    slots.update(re.findall(r't->(pfn\w+)\s*=\s*(\w+);',body))
assert len(slots)==168 and 'NULL' not in slots.values()
for name,fn in slots.items():
    if name in {'pfnCheckCounter','pfnCheckDirectFlipSupport','pfnAssignDebugBinary',
                'pfnRetrieveShaderComment','pfnGetMipPacking'}:
        print(f't->{name} = [](auto... args) noexcept {{ logLine("unsupported {name}"); '
              f'return Guard<{fn}, decltype(Table::{name})>::call(args...); }};')
    elif name == 'pfnDestroyDevice': # deletes the lock the guard would hold
        print(f't->{name} = {fn};')
    elif fn.startswith('tritonStub'):
        print(f't->{name} = Guard<&Table::{name}, decltype(t->{name})>::call;')
    else:
        print(f't->{name} = Guard<{fn}, decltype(t->{name})>::call;')
