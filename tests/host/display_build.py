#!/usr/bin/env python3
"""Exact display build-recipe slices with mock objects, never a target audit."""
import ast
import hashlib
from pathlib import Path
import runpy
import tempfile


def main(root):
    recipe = root / 'scripts/build-opd2515-legacy-display-27.py'
    tree = ast.parse(recipe.read_text())
    nodes = tree.body
    def assignment(name):
        return next(n for n in nodes if isinstance(n, ast.Assign) and
                    any(isinstance(t, ast.Name) and t.id == name for t in n.targets))
    def evaluate(node, ns):
        exec(compile(ast.Module(body=[node], type_ignores=[]), str(recipe), 'exec'), ns)
    strip = next(n for n in nodes if isinstance(n, ast.FunctionDef) and n.name == 'strip_late_ctor')
    ctor = '__GLOBAL__sub_I_NativeLegacyDisplay.cpp'
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        raw = out / 'NativeLegacyDisplay.o'
        raw.write_bytes(b'mock original object with constructor section')
        ns = {'Path': Path, 'OUT': out, 'obj': raw, 'llvm': out,
              'require': lambda ok, message: None if ok else (_ for _ in ()).throw(AssertionError(message)),
              'object_symbols': lambda data: [(ctor, 0, 3)]}
        def mock_run(args):
            assert args[1] == '--remove-section=__DATA,__mod_init_func'
            assert args[2] == '--globalize-symbol=' + ctor
            Path(args[-1]).write_bytes(b'mock stripped object:' + Path(args[-2]).read_bytes())
        ns['run'] = mock_run
        evaluate(strip, ns)
        evaluate(assignment('late'), ns)
        late = ns['late']
        assert late.name == 'NativeLegacyDisplay.late.o' and late.read_bytes() != raw.read_bytes()
        evaluate(assignment('display_watch_objects'), ns)
        inputs = runpy.run_path(str(root / 'scripts/driver-inputs.py'))
        assert ns['display_watch_objects'] == inputs['DISPLAY_OBJECTS']
        assert ns['display_watch_objects'][0] == late.name
        audit = assignment('audit_targets')
        archive = assignment('archive_objects')
        assert isinstance(audit.value, ast.List) and isinstance(archive.value, ast.List)
        assert isinstance(audit.value.elts[0], ast.Name) and audit.value.elts[0].id == 'late'
        assert isinstance(archive.value.elts[0], ast.Name) and archive.value.elts[0].id == 'late'
        assert audit.lineno < archive.lineno < assignment('display_watch_objects').lineno
        # Writer and reader parse the same actual BSD ar bytes, including odd
        # padding, long names and symbol-table members, without assuming .o names.
        parser = next(n for n in nodes if isinstance(n, ast.FunctionDef) and n.name == 'archive_manifest')
        evaluate(parser, dict_ns := dict(ns, hashlib=hashlib))
        entries = [('__.SYMDEF', b'ignored symbol table'), (late.name, late.read_bytes())]
        blob = bytearray(b'!<arch>\n')
        for name, body in entries:
            name_bytes = name.encode()
            body = name_bytes + body
            fields = [('#1/' + str(len(name_bytes)), 16), ('0', 12), ('0', 6), ('0', 6), ('100644', 8), (str(len(body)), 10)]
            blob.extend(''.join(v.ljust(w) for v, w in fields).encode() + b'`\n' + body)
            if len(body) & 1:
                blob.extend(b'\n')
        archive_path = out / 'libNativeLegacyDisplay.late.a'
        archive_path.write_bytes(blob)
        manifest = [[late.name, hashlib.sha256(late.read_bytes()).hexdigest()]]
        assert dict_ns['archive_manifest'](archive_path) == manifest
        assert inputs['ar_manifest'](archive_path) == manifest
        archive_path.write_bytes(blob[:-4])
        for parse in [dict_ns['archive_manifest'], inputs['ar_manifest']]:
            try:
                parse(archive_path)
            except (ValueError, AssertionError):
                pass
            else:
                raise AssertionError('truncated archive accepted')
    print('display build wiring: real strip output/receipt/audit/archive names agree; BSD ar parser parity and truncation refusal passed (mocks, no target build)')


if __name__ == '__main__':
    main(Path(__file__).resolve().parents[2])
