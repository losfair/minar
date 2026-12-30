CC ?= cc
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),OpenBSD)
CPPFLAGS ?= $(shell pkg-config --cflags jansson 2>/dev/null || echo -I/usr/local/include)
LDLIBS ?= $(shell pkg-config --libs jansson 2>/dev/null || echo -L/usr/local/lib -ljansson) -ledit -lcurses
else
CPPFLAGS ?=
LDLIBS ?= -ljansson -ledit
endif
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
LDFLAGS ?=
VERSION ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo dev)
ASAN_CFLAGS = -std=c11 -g -O1 -fsanitize=address,undefined -Wall -Wextra -Werror
.DEFAULT_GOAL := minar

define EMBED_PY
s = open("minar.c", encoding="utf-8").read()
o, i, n = [], 0, len(s)
NL, BS, DQ, SQ, OP = chr(10), chr(92), chr(34), chr(39), "+-*/&<>%:=|."
while i < n:
    if s[i:i+2] == "/*":
        e = s.find("*/", i + 2); i = n if e < 0 else e + 2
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
        if 0 < k < len(o) - 1:
            pt, pv = o[k-1]
            nt, nv = o[k+1]
            if (pt == "I" and nt == "I") or (pt == "O" and nt == "O" and pv in OP and nv in OP):
                r.append(" ")
    else:
        if t == "P" and r and not r[-1].endswith(NL): r.append(NL)
        r.append(v)
        if t == "O" and v == "{": d += 1
        elif t == "O" and v == "}":
            d -= 1
            if d == 0: r.append(NL)
b = ("".join(r).strip() + NL).encode("utf-8")
open("minar_source.inc", "w", encoding="utf-8").write(",".join(str(x) for x in b) + NL)
endef
export EMBED_PY

minar_source.inc: minar.c Makefile
	@python3 -c "$$EMBED_PY"

minar: minar.c minar_source.inc
	$(CC) $(CPPFLAGS) $(CFLAGS) -DMINAR_HAS_SOURCE -DMINAR_VERSION=\"$(VERSION)\" $(LDFLAGS) -o $@ minar.c $(LDLIBS)

minar-asan: minar.c minar_source.inc
	$(CC) $(CPPFLAGS) $(ASAN_CFLAGS) -DMINAR_HAS_SOURCE -DMINAR_VERSION=\"$(VERSION)\" $(LDFLAGS) -o $@ minar.c $(LDLIBS)

test: minar minar-asan
	python3 test.py ./minar
	python3 test.py ./minar-asan

clean:
	rm -f minar minar-asan minar_source.inc

.PHONY: test clean
