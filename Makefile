CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
ASAN_CFLAGS = -std=c11 -g -O1 -fsanitize=address,undefined -Wall -Wextra -Werror

define EMBED_PY
s = open("minar.c").read()
o, i, n = [], 0, len(s)
NL, BS, DQ, SQ = chr(10), chr(92), chr(34), chr(39)
while i < n:
    if s[i:i+2] == "/*":
        i = s.find("*/", i + 2) + 2
    elif s[i:i+2] == "//":
        j = s.find(NL, i); i = n if j < 0 else j
    elif s[i] in (DQ, SQ):
        q, j = s[i], i + 1
        while j < n and s[j] != q: j += 2 if s[j] == BS else 1
        o.append(("S", s[i:j+1])); i = j + 1
    elif s[i] == "#" and (i == 0 or s[i-1] == NL):
        j = s.find(NL, i); j = n if j < 0 else j + 1
        line = s[i:j]
        k = line.find("/*")
        if k >= 0: line = line[:k].rstrip() + NL
        o.append(("P", line)); i = j
    elif s[i].isspace():
        if not o or o[-1][0] != "W": o.append(("W", " "))
        i += 1
    elif s[i].isalnum() or s[i] == "_":
        j = i + 1
        while j < n and (s[j].isalnum() or s[j] == "_"): j += 1
        o.append(("I", s[i:j])); i = j
    else:
        o.append(("O", s[i])); i += 1
r, d = [], 0
for k, (t, v) in enumerate(o):
    if t == "W":
        if 0 < k < len(o) - 1 and o[k-1][0] == "I" and o[k+1][0] == "I": r.append(" ")
    else:
        if t == "P" and r and not r[-1].endswith(NL): r.append(NL)
        r.append(v)
        if t == "O" and v == "{": d += 1
        elif t == "O" and v == "}":
            d -= 1
            if d == 0: r.append(NL)
b = ("".join(r).strip() + NL).encode()
open("minar_source.inc", "w").write(",".join(str(x) for x in b) + NL)
endef
export EMBED_PY

minar_source.inc: minar.c
	@python3 -c "$$EMBED_PY"

minar: minar.c minar_source.inc
	$(CC) $(CFLAGS) -DMINAR_HAS_SOURCE -o $@ minar.c -ljansson -ledit

minar-asan: minar.c minar_source.inc
	$(CC) $(ASAN_CFLAGS) -DMINAR_HAS_SOURCE -o $@ minar.c -ljansson -ledit

test: minar minar-asan
	python3 test.py ./minar
	python3 test.py ./minar-asan

clean:
	rm -f minar minar-asan minar_source.inc

.PHONY: test clean
