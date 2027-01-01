#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Mock tool invocations and AST wiring only; not an SDK/object/firmware build."""
import ast
from pathlib import Path
import runpy
import tempfile


def main(root):
    script = root / 'scripts/incr-compile-drivers.py'
    module = runpy.run_path(str(script))
    rebuild = module['rebuild_surface_driver']
    scope = rebuild.__globals__
    with tempfile.TemporaryDirectory() as tmp:
        t=Path(tmp); kits=t/'kits'; out=t/'out'; llvm=t/'llvm'; out.mkdir()
        calls=[]
        ctor='__GLOBAL__sub_I_Opd2515AgxAccelerator.cpp'
        def compile_cpp(src,dst,**kwargs):
            assert src==kits/'Opd2515AgxAccelerator.cpp' and dst==out/'Opd2515AgxAccelerator.o'
            assert kwargs=={'werror':False}
            calls.append('compile');dst.write_bytes(b'object fixture, never linked')
        def run(cmd,**kwargs):
            assert cmd==[llvm/'llvm-objcopy','--remove-section=__DATA,__mod_init_func','--globalize-symbol='+ctor,
                         out/'Opd2515AgxAccelerator.o',out/'Opd2515AgxAccelerator.late.o']
            assert calls==['compile'];calls.append('strip');cmd[-1].write_bytes(b'late fixture')
        scope['run']=run
        scope['object_symbols']=lambda data:[(ctor,0,15)] if data==b'late fixture' else []
        late=rebuild(kits,out,llvm,compile_cpp)
        assert late.name=='Opd2515AgxAccelerator.late.o' and calls==['compile','strip']
        # Missing constructor must fail before returning an object for the archive.
        calls.clear();scope['object_symbols']=lambda data:[]
        try:
            rebuild(kits,out,llvm,compile_cpp)
        except AssertionError:
            pass
        else:
            raise AssertionError('missing constructor accepted')
    tree=ast.parse(script.read_text())
    drivers=next(n for n in tree.body if isinstance(n,ast.FunctionDef) and n.name=='do_drivers')
    statements=[ast.unparse(n) for n in drivers.body]
    built=next(i for i,s in enumerate(statements) if s=='surface_late = rebuild_surface_driver(kits, out, llvm, compile_cpp)')
    audited=next(i for i,s in enumerate(statements) if s=='audited_objs.extend((video_obj, surface_late))')
    audit_call=next(i for i,s in enumerate(statements) if 'audit_mod.audit_objects(' in s)
    archive=next(i for i,s in enumerate(statements) if s.startswith('replace_objs = '))
    write=next(i for i,s in enumerate(statements) if "'ar', 'r', disp_ar, *replace_objs" in s)
    assert built<audited<audit_call<archive<write
    assignment=drivers.body[archive]
    assert isinstance(assignment.value,ast.List) and any(isinstance(n,ast.Name) and n.id=='surface_late' for n in assignment.value.elts)
    print('surface build wiring: mock compile/strip, missing-ctor refusal, audit-before-archive passed (no target build)')


if __name__=='__main__':
    main(Path(__file__).resolve().parents[2])
