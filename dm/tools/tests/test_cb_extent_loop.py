"""Conservative proofs for generated countdown loops in uniform indexing."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'gfx/tools'))
import cb_extent


SHADER = '''
struct args { constant T* vp_c3 [[id(0)]]; };
int _1 = 2;
bool _2;
int _3;
do {
    _3 = _1;
    int _4 = _3 * 4 + 3;
    float x = (*spvDescriptorSet0.vp_c3)._m0[_4].x;
    if (x > 0) { break; }
    _2 = _3 <= 1;
    int _5 = _3 + (-1);
    _1 = _5;
} while (!_2);
'''
BINDINGS = [{'kind': 'cbuf', 'reg': 0, 'msl_name': 'vp_c3'}]


def test_bounded_countdown_and_duplicate_entry_points():
    assert cb_extent.extents(SHADER, BINDINGS) == {0: 192}
    assert cb_extent.extents(SHADER + SHADER, BINDINGS) == {0: 192}


def test_ambiguous_loops_are_not_bounded():
    variants = [
        SHADER.replace('int _4 =', '_1 = 100; int _4 ='),
        SHADER.replace('int _4 =', '_3 = 100; int _4 ='),
        SHADER.replace('int _4 =', 'mutate(_3); int _4 ='),
        SHADER.replace('int _4 =', 'if (mutate(_3)) {} int _4 ='),
        SHADER.replace('int _4 =', 'int _9 = 1 + mutate(3, _3); int _4 ='),
        SHADER.replace('int _4 =', '#define HACK 1\n int _4 ='),
        SHADER.replace('int _4 =', 'int* p = &_3; int _4 ='),
        SHADER.replace('int _4 =', 'thread int& alias = _3; alias = 99; int _4 ='),
        SHADER.replace('int _4 =', 'thread int& alias = (_3); alias = 99; int _4 ='),
        SHADER.replace('int _4 =', 'thread int& alias{_3}; alias = 99; int _4 ='),
        SHADER.replace('int _4 =', 'auto fn = [&] { _3 = 99; }; int _4 ='),
        SHADER.replace('int _4 =', 'mutate<int>(_3); int _4 ='),
        SHADER.replace('int _4 =', '(*fp)(_3); int _4 ='),
        SHADER.replace('_3 * 4 + 3', '(_3 * 2147483647) >> 30'),
        SHADER.replace('_3 * 4 + 3', 'int(short(_3 + 32766)) - 32766'),
        SHADER.replace('int _1 = 2', 'int _1 = ' + '9' * 5000),
        SHADER.replace('    _2 =', '    if (x > 0)\n    _2 ='),
        SHADER.replace('    _2 =', '    if (x > 0) continue;\n    _2 ='),
        SHADER.replace('_3 * 4 + 3', '_3 << 99'),
        SHADER.replace('(-1)', '(-2)'),
        SHADER.replace('_3 <= 1', '_3 <= 0'),
        SHADER + SHADER.replace('int _1 = 2', 'int _1 = 7'),
        SHADER + '\nint _3;\n',
        SHADER + '\nfloat _3;\n',
        SHADER + '\nT* _3;\n',
        SHADER.replace('if (x > 0)', '/* unmatched } */ if (x > 0)'),
    ]
    for shader in variants:
        assert cb_extent.extents(shader, BINDINGS) == {}, shader


def test_guarded_nested_index_from_countdown():
    shader = '''
struct args { constant T* vp_c3 [[id(0)]]; };
int _1 = 2;
bool _2;
int _3;
do {
    _3 = _1;
    int _4 = _3 << 4;
    int _5 = _4 + 352;
    uint _6 = uint(int(uint(_5) >> uint(2)));
    uint _7 = uint(int(uint(int(_6)) >> uint(2)));
    int _8 = int(_7);
    bool _9 = unknown;
    float x = (*spvDescriptorSet0.vp_c3)._m0[_9 ? _8 : 0].x;
    if (x > 0) { break; }
    _2 = _3 <= 1;
    int _10 = _3 + (-1);
    _1 = _10;
} while (!_2);
'''
    assert cb_extent.extents(shader, BINDINGS) == {0: 400}
