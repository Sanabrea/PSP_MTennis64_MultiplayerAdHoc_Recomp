# The marathon scene's inputs (press-marathon.txt): the user's PSP session of 2026-12-14 (build
# c71bcea, the PSP switched itself off in it) in one run, the modes in the order played there, each
# left from its pause menu about 25 s into the match as the user did: exhibition singles (mac-check's
# quit scene), exhibition doubles, Bowser Stage singles and doubles, Mushroom Cup singles (left with
# End Game, no save), then Mushroom Cup doubles, where the PSP stopped 28 s in; full-match then plays
# that cup to its end. Each mode is entered from the Main Menu (cursor on 1 Player): 1 Player, a
# character (another one each time), the play mode, singles or doubles, then A every 300 VIs.
#   python3 -I marathon.py ../mac-check/press-quit.txt CUP_QUIT exd:17876 bws:22882 bwd:29088 cups:33761 cupd:38836
# CUP_QUIT: the cup's End Game after its pause menu's fifth icon (Save): VI/button pairs after the pause,
# 600/0400+640/0400+680/0400+760/8000+900/0200+960/8000 (down three times to End Game, A, left off
# Cancel, A). The mode:VI pairs: where each match's code loaded (found by running the steps in turn).
import sys
A, START, UP, DOWN, LEFT, RIGHT = 0x8000, 0x1000, 0x0800, 0x0400, 0x0200, 0x0100
ev = []
def press(v, b): ev.append((v, b)); ev.append((v + 6, 0))
base = [x for x in open(sys.argv[1]).read().strip().split(',') if int(x.split(':')[0]) <= 13566]
CUP_TAIL = [tuple(int(x, 16) if i else int(x) for i, x in enumerate(t.split('/'))) for t in (sys.argv[2].split('+') if sys.argv[2] != '-' else [])]
known = dict((k, int(v)) for k, v in (a.split(':') for a in sys.argv[3:]))
# (name, right presses on Player Select, Play Mode moves, doubles)
plan = [('exd', 2, [], True), ('bws', 4, [DOWN], False), ('bwd', 6, [DOWN], True),
        ('cups', 1, [RIGHT], False), ('cupd', 3, [RIGHT], True)]
def quit_cup(q, tail):
    press(q, START)
    for k in (80, 120, 160, 200): press(q + k, RIGHT)
    press(q + 260, A)
    for v, b in tail: press(q + v, b)
def quit_at(q):
    press(q, START)
    for k in (80, 120, 160): press(q + k, RIGHT)
    press(q + 200, A); press(q + 300, UP); press(q + 400, A); press(q + 500, LEFT); press(q + 560, A)
M = 13900
for name, rights, moves, dbl in plan:
    press(M, A)                                   # 1 Player
    for i in range(rights): press(M + 300 + 40 * i, RIGHT)
    press(M + 600, A)                             # the character
    for i, b in enumerate(moves): press(M + 900 + 60 * i, b)
    press(M + 1100, A)                            # the play mode
    if dbl: press(M + 1400, RIGHT)
    press(M + 1500, A)                            # singles / doubles
    s = known.get(name)
    end = s + 1500 if s else M + 1500 + 6000
    for v in range(M + 1800, end - 300, 300): press(v, A)
    if not s: break
    if name == 'cupd': break                       # the last one: played on (see the run)
    if name.startswith('cup'): quit_cup(end, CUP_TAIL)
    else: quit_at(end)
    M = end + (1400 if name.startswith('cup') else 1000)
ev.sort()
print(','.join(base + ['%d:%04X' % (v, b) for v, b in ev]))
