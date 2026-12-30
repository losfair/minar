#!/usr/bin/env python3
"""Mock tests for minar: fake claude/codex/agy on a temporary PATH, temporary HOME.

usage: python3 test.py [path/to/minar]   (or MINAR_BIN=./minar-asan python3 test.py)
"""
import json, os, signal, subprocess, sys, tempfile, time, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
MINAR = os.path.abspath(sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith('-')
                        else os.environ.get('MINAR_BIN', os.path.join(HERE, 'minar')))

FAKE = r'''
import json, os, re, signal, subprocess, sys
drv = os.path.basename(sys.argv[0])
LOG, WIN = os.environ['FAKE_LOG'], int(os.environ.get('FAKE_WIN', '1000000'))

def emit(tool, body=None):
    kw = {'input': body} if body is not None else {'stdin': subprocess.DEVNULL}
    return subprocess.run([os.environ['MINAR_BIN'], 'call', tool], capture_output=True, text=True, **kw)

def reply(msg, done_ev='ok'):
    r = emit('post', msg)
    assert r.returncode == 0, r.stdout
    return emit('done', done_ev)

def ask(msg, q):
    r = emit('post', msg)
    assert r.returncode == 0, r.stdout
    return emit('need_human', q)

def log(**k):
    k.update(pid=os.getpid(), drv=drv)
    with open(LOG, 'a') as f: f.write(json.dumps(k) + '\n')

def term(*_):
    log(ev='sigterm')
    if os.environ.get('FAKE_IGNTERM'): return
    os._exit(143)
signal.signal(signal.SIGTERM, term)
log(ev='start', argv=sys.argv[1:], env={k: os.environ.get(k) for k in
    ('DISABLE_AUTO_COMPACT', 'AGY_CLI_AUTO_COMPACT_OVERRIDE', 'MY_VAR')})

def out(o):
    sys.stdout.write(json.dumps(o) + '\n'); sys.stdout.flush()

def inp():
    l = sys.stdin.readline()
    if not l:
        log(ev='eof')
        if os.environ.get('FAKE_IGNTERM'):
            import time
            while True: time.sleep(10)
        sys.exit(0)
    m = json.loads(l); log(ev='recv', msg=m); return m

def hang():
    log(ev='waiting')
    while True: inp()

def ctx_of(t):
    m = re.search(r'CTX=(\d+)', t); return int(m.group(1)) if m else 100

def starts_count():
    if not os.path.exists(LOG): return 0
    with open(LOG) as f: return sum(1 for l in f if json.loads(l).get('ev') == 'start')

def claude():
    if os.environ.get('FAKE_BLOCK_STDIN'):
        import time
        log(ev='waiting')
        while True: time.sleep(10)
    nudge_step = 0
    while True:
        m = inp()
        if m.get('type') != 'user': continue
        t = m['message']['content'][0]['text']; n = ctx_of(t)
        def delta(s): out({'type': 'stream_event', 'event': {'type': 'content_block_delta', 'index': 0, 'delta': {'type': 'text_delta', 'text': s}}})
        def use(*blocks): out({'type': 'assistant', 'message': {'content': list(blocks), 'usage': {'input_tokens': n // 2, 'cache_creation_input_tokens': n // 4, 'cache_read_input_tokens': n - n // 2 - n // 4}}})
        def res(id, c): out({'type': 'user', 'message': {'content': [{'type': 'tool_result', 'tool_use_id': id, 'content': c}]}})
        def fin(in_tok=None):
            mu = {'claude-x': {'contextWindow': WIN}, 'claude-small': {'contextWindow': 1000}} if WIN else {}
            k = n if in_tok is None else in_tok
            out({'type': 'result', 'subtype': 'success', 'is_error': False,
                 'usage': {'input_tokens': k, 'cache_creation_input_tokens': k * 2, 'cache_read_input_tokens': k * 4, 'output_tokens': 17},
                 'modelUsage': mu})
        if 'SET_TITLE:' in t:
            val = t.split('SET_TITLE:', 1)[1].split('\n', 1)[0]
            rt = emit('title', val)
            reply(rt.stdout.strip(), 'ok')
            delta(rt.stdout.strip())
            fin()
            continue
        if 'HOST_EVENTS' in t:
            r_st = emit('status')
            assert r_st.returncode == 0 and '"driver":"claude"' in r_st.stdout and '"cwd":' in r_st.stdout, r_st.stdout
            r_bad = emit('need_human')
            assert r_bad.returncode == 1 and '"ok":false' in r_bad.stdout, (r_bad.returncode, r_bad.stdout)
            r_nodone = emit('done', 'too early')
            assert r_nodone.returncode == 1 and 'call post' in r_nodone.stdout, (r_nodone.returncode, r_nodone.stdout)
            r_nonh = emit('need_human', 'too early')
            assert r_nonh.returncode == 1 and 'call post' in r_nonh.stdout, (r_nonh.returncode, r_nonh.stdout)
            r_epost = emit('post')
            assert r_epost.returncode == 1 and 'post requires' in r_epost.stdout, (r_epost.returncode, r_epost.stdout)
            r_unk = emit('don', 'typo')
            assert r_unk.returncode == 1 and '"unknown tool"' in r_unk.stdout, (r_unk.returncode, r_unk.stdout)
            r3 = emit('handoff')
            assert r3.returncode == 0 and '"ok":true' in r3.stdout, r3.stdout
            r_pjson = emit('post', '{"raw":true}')
            assert r_pjson.returncode == 0, r_pjson.stdout
            r_pstdin = emit('post', 'line1\nline2\n')
            assert r_pstdin.returncode == 0, r_pstdin.stdout
            r_cliarg = subprocess.run([os.environ['MINAR_BIN'], 'call', 'post', 'disallowed'], stdin=subprocess.DEVNULL, capture_output=True, text=True)
            assert r_cliarg.returncode == 2 and 'body on stdin' in r_cliarg.stderr, (r_cliarg.returncode, r_cliarg.stderr)
            r4 = emit('done', 'checked')
            assert r4.returncode == 0, r4.stdout
            delta('internal monologue only'); use({'type': 'text', 'text': 'internal monologue only'}); fin(5); continue
        if 'NH_WITH_WORK' in t:
            r = ask('Which port should I use?', 'which port?')
            assert r.returncode == 0, r.stdout
            use({'type': 'tool_use', 'id': 'tnh0', 'name': 'Bash', 'input': {'command': 'emit need_human'}})
            res('tnh0', r.stdout)
            use({'type': 'tool_use', 'id': 'tnhw', 'name': 'Bash', 'input': {'command': 'unblocked prep'}})
            res('tnhw', 'done prep')
            msg = 'Asked and finished unblocked prep.'
            delta(msg); use({'type': 'text', 'text': msg}); fin(5); continue
        if 'TOOL_NO_TAG' in t or ('No turn-end host call received' in t and os.environ.get('FAKE_TOOL_NOTAG')):
            use({'type': 'tool_use', 'id': 'tnt', 'name': 'Bash', 'input': {'command': 'check'}})
            res('tnt', 'ok')
            msg = 'checked, still no event'
            delta(msg); use({'type': 'text', 'text': msg}); fin(5); continue
        if 'BLOCKSTDIN' in t:
            pass
        if 'ERRTEXT' in t:
            delta('API error: overloaded'); use({'type': 'text', 'text': 'API error: overloaded'})
            out({'type': 'result', 'subtype': 'error_during_execution', 'is_error': True, 'result': 'overloaded'}); continue
        if 'NUDGE_PROGRESS' in t or nudge_step > 0:
            nudge_step += 1
            if nudge_step < 3:
                use({'type': 'tool_use', 'id': 'tn%d' % nudge_step, 'name': 'Bash', 'input': {'command': 'step %d' % nudge_step}})
                res('tn%d' % nudge_step, 'ok')
                msg = 'finished step %d, next step soon' % nudge_step
                delta(msg); use({'type': 'text', 'text': msg}); fin(5); continue
            msg = 'all 3 steps complete'
            reply(msg, 'all 3 steps')
            nudge_step = 0
            delta(msg); use({'type': 'text', 'text': msg}); fin(5); continue
        if 'NEED_HUMAN' in t:
            msg = 'Which port should I bind?'
            ask(msg, 'choose port')
            delta(msg); use({'type': 'text', 'text': msg}); fin(5); continue
        if 'need_human shown; user can steer anytime' in t:
            use({'type': 'tool_use', 'id': 'tnh1', 'name': 'Bash', 'input': {'command': 'prep unblocked'}})
            res('tnh1', 'prepped')
            msg = 'Prepped everything else; still need port.'
            ask(msg, 'choose port')
            delta(msg); use({'type': 'text', 'text': msg}); fin(5); continue
        if t.strip() == '8080':
            msg = 'Bound port 8080.'
            reply(msg, 'bound 8080')
            delta(msg); use({'type': 'text', 'text': msg}); fin(5); continue
        if 'STUBBORN' in t or 'No turn-end host call received' in t:
            msg = 'just chatting without event'
            delta(msg); use({'type': 'text', 'text': msg}); fin(5); continue
        if 'HANG' in t: delta('hanging'); hang()
        if 'PROGCRASH' in t:
            sc = starts_count()
            if sc in (1, 2): log(ev='crash'); os._exit(1)
            if sc == 3:
                use({'type': 'tool_use', 'id': 'tp1', 'name': 'Bash', 'input': {'command': 'prog'}})
                res('tp1', 'ok'); log(ev='crash'); os._exit(1)
        elif 'CRASHONCE' in t:
            if starts_count() == 1:
                use({'type': 'tool_use', 'id': 'tc1', 'name': 'Bash', 'input': {'command': 'step1'}})
                res('tc1', 'step1-ok'); log(ev='crash'); os._exit(1)
        elif 'CRASH' in t: log(ev='crash'); os._exit(1)
        if 'ERRONCE' in t and starts_count() == 1:
            out({'type': 'result', 'subtype': 'error_during_execution', 'is_error': True, 'result': 'overloaded'}); continue
        if 'MULTI' in t:
            use({'type': 'text', 'text': 'First.'}, {'type': 'tool_use', 'id': 't4', 'name': 'Bash', 'input': {'command': 'x'}})
            res('t4', 'x-out'); use({'type': 'text', 'text': 'Second'})
        if 'STEERRACE' in t:
            delta('working'); log(ev='waiting')
            bg = inp()
            assert bg.get('type') == 'control_request' and bg['request'].get('subtype') == 'background_tasks', bg
            s = inp()
            assert s.get('type') == 'user', s
            out({'type': 'assistant', 'message': {'content': [{'type': 'text', 'text': 'working'}]}})
            out({'type': 'result', 'subtype': 'success', 'is_error': False, 'queued_turn_count': 0,
                 'user_message_uuids': [m.get('uuid')], 'usage': {'input_tokens': 5, 'output_tokens': 2}, 'modelUsage': {}})
            reply('after-steer', 'steerrace')
            delta('after-steer'); use({'type': 'text', 'text': 'after-steer'})
            out({'type': 'result', 'subtype': 'success', 'is_error': False, 'queued_turn_count': 0,
                 'user_message_uuids': [s.get('uuid')], 'usage': {'input_tokens': 5, 'output_tokens': 2}, 'modelUsage': {}}); continue
        if 'STEER' in t:
            delta('working...'); log(ev='waiting')
            bg = inp()
            assert bg.get('type') == 'control_request' and bg['request'].get('subtype') == 'background_tasks', bg
            s = inp()
            assert s.get('type') == 'user', s
            stxt = s['message']['content'][0]['text']
            reply('working... -> ' + stxt, 'steered')
            delta(' -> ' + stxt); use({'type': 'text', 'text': 'working... -> ' + stxt})
            out({'type': 'result', 'subtype': 'success', 'is_error': False,
                 'usage': {'input_tokens': 10, 'cache_creation_input_tokens': 0, 'cache_read_input_tokens': 0, 'output_tokens': 5},
                 'modelUsage': {'claude-x': {'contextWindow': WIN}}}); continue
        if 'MID_HO_NH' in t and starts_count() == 1:
            ask('Which port?', 'which port?')
            use({'type': 'tool_use', 'id': 'mh1', 'name': 'Bash', 'input': {'command': 'echo step1'}})
            res('mh1', 'step1-ok')
            c = inp()
            out({'type': 'control_response', 'response': {'subtype': 'success', 'request_id': c['request_id']}})
            out({'type': 'result', 'subtype': 'error_during_execution', 'is_error': True, 'terminal_reason': 'aborted_tools'})
            continue
        if 'MID_HO_NH' in t and starts_count() == 2:
            # Second window finishes remaining unblocked work without calling done or need_human again -> must still pause for human reply
            delta('still waiting on port'); use({'type': 'text', 'text': 'still waiting on port'}); fin(); continue
        if 'MID_HO' in t and starts_count() == 1:
            # Usage arrives on assistant(tool_use); minar must NOT cancel until tool_result completes!
            use({'type': 'tool_use', 'id': 'mh1', 'name': 'Bash', 'input': {'command': 'echo step1'}})
            res('mh1', 'step1-ok')
            c = inp()
            assert c.get('type') == 'control_request' and c['request'].get('subtype') == 'interrupt', c
            out({'type': 'control_response', 'response': {'subtype': 'success', 'request_id': c['request_id']}})
            out({'type': 'result', 'subtype': 'error_during_execution', 'is_error': True, 'terminal_reason': 'aborted_tools',
                 'usage': {'input_tokens': 100, 'cache_creation_input_tokens': 0, 'cache_read_input_tokens': 0, 'output_tokens': 10},
                 'modelUsage': {'claude-x': {'contextWindow': WIN}}})
            continue
        if 'SLOW' in t:
            delta('partial'); log(ev='waiting'); c = inp()
            out({'type': 'control_response', 'response': {'subtype': 'success', 'request_id': c['request_id']}})
            out({'type': 'result', 'subtype': 'error_during_execution', 'is_error': True, 'terminal_reason': 'aborted_tools'}); continue
        if 'PAR' in t:
            use({'type': 'tool_use', 'id': 't1', 'name': 'Bash', 'input': {'command': 'echo one'}},
                {'type': 'tool_use', 'id': 't2', 'name': 'WebSearch', 'input': {'query': 'q two'}})
            res('t2', 'two-out'); res('t1', [{'type': 'text', 'text': 'one-out'}])
        if 'SURROGATE' in t:
            use({'type': 'tool_use', 'id': 'ts1', 'name': 'Bash', 'input': {'command': 'echo emoji'}})
            sys.stdout.write('{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"ts1","content":"cut \\ud83d ok"}]}}\n')
            sys.stdout.flush()
            reply('hi', 'surrogate')
            delta('hi'); use({'type': 'text', 'text': 'hi'})
            sys.stdout.write('{"type":"result","subtype":"success","is_error":false,"result":"done \\ud83d","usage":{"input_tokens":1,"output_tokens":1},"modelUsage":{}}\n')
            sys.stdout.flush(); continue
        if 'NULOUT' in t:
            use({'type': 'tool_use', 'id': 'tn1', 'name': 'Bash', 'input': {'command': 'head -c 8 /bin/ls'}})
            res('tn1', 'ELF\x00tail')
        if 'BIG' in t:
            use({'type': 'tool_use', 'id': 't3', 'name': 'Bash', 'input': {'command': 'big'}})
            res('t3', 'A' * 20000 + 'B' * 20000)
        if 'THINK' in t:
            out({'type': 'stream_event', 'event': {'type': 'content_block_delta', 'index': 0, 'delta': {'type': 'thinking_delta', 'thinking': 'plan: '}}})
            out({'type': 'stream_event', 'event': {'type': 'content_block_delta', 'index': 0, 'delta': {'type': 'thinking_delta', 'thinking': 'check claude'}}})
        reply('Hello from claude', 'ok')
        delta('Hello '); delta('from claude')
        use({'type': 'text', 'text': 'Hello from claude'})
        fin()

def codex():
    stubborn = False
    while True:
        m = inp(); meth, mid = m.get('method'), m.get('id')
        if meth == 'initialize':
            if os.environ.get('FAKE_HS_HANG'): hang()
            if os.environ.get('FAKE_HS_DELAY'):
                import time; log(ev='hs_wait'); time.sleep(0.35)
            out({'id': mid, 'result': {'userAgent': 'fake'}})
        elif meth == 'thread/start': out({'id': mid, 'result': {'thread': {'id': 'th-1'}}})
        elif meth == 'turn/start':
            t = m['params']['input'][0]['text']; n = ctx_of(t); turn = 'tu-%d' % mid
            out({'id': mid, 'result': {'turn': {'id': turn}}})
            out({'id': 900, 'method': 'item/commandExecution/requestApproval', 'params': {}}); inp()
            def done(st): out({'method': 'turn/completed', 'params': {'turn': {'id': turn, 'status': st}}})
            if 'HANG' in t: hang()
            if 'CRASHONCE' in t:
                if starts_count() == 1:
                    out({'method': 'item/completed', 'params': {'item': {'type': 'commandExecution', 'command': 'step1', 'aggregatedOutput': 'step1-ok'}}})
                    log(ev='crash'); os._exit(1)
            elif 'CRASH' in t: log(ev='crash'); os._exit(1)
            if 'ERRONCE' in t and starts_count() == 1:
                out({'method': 'turn/completed', 'params': {'turn': {'id': turn, 'status': 'failed', 'error': {'message': 'rate_limit'}}}}); continue
            if 'STEER_HOTLOOP' in t:
                import select, time
                out({'method': 'item/agentMessage/delta', 'params': {'delta': 'active'}})
                log(ev='waiting'); s = inp()
                assert s.get('method') == 'turn/steer', s
                out({'id': s['id'], 'error': {'code': -32601, 'message': 'unsupported'}})
                # Keep turn active for 0.4s; reject any extra turn/steer if minar loops
                end = time.time() + 0.4
                while time.time() < end:
                    if select.select([sys.stdin], [], [], 0.05)[0]:
                        extra = inp()
                        if extra.get('method') == 'turn/steer':
                            out({'id': extra['id'], 'error': {'code': -32601, 'message': 'unsupported'}})
                out({'method': 'item/completed', 'params': {'item': {'type': 'agentMessage', 'text': 'active'}}})
                done('completed')
                m2 = inp()
                assert m2.get('method') == 'turn/start', m2
                t2 = 'tu-%d' % m2['id']
                out({'id': m2['id'], 'result': {'turn': {'id': t2}}})
                stxt = m2['params']['input'][0]['text']
                reply('fallback:' + stxt, 'hotloop-ok')
                out({'method': 'item/agentMessage/delta', 'params': {'delta': 'fallback:' + stxt}})
                out({'method': 'item/completed', 'params': {'item': {'type': 'agentMessage', 'text': 'fallback:' + stxt}}})
                out({'method': 'turn/completed', 'params': {'turn': {'id': t2, 'status': 'completed'}}}); continue
            if 'STEERQUEUE' in t:
                out({'method': 'item/agentMessage/delta', 'params': {'delta': 'first'}})
                log(ev='waiting'); s = inp()
                assert s.get('method') == 'turn/steer', s
                log(ev='steer_got')
                # Wait briefly so second steer arrives while steer-A is still in flight
                import time; time.sleep(0.25)
                out({'method': 'item/completed', 'params': {'item': {'type': 'agentMessage', 'text': 'first'}}})
                done('completed')
                out({'id': s['id'], 'error': {'code': -32000, 'message': 'no active turn'}})
                m2 = inp()
                assert m2.get('method') == 'turn/start', m2
                t2 = 'tu-%d' % m2['id']
                out({'id': m2['id'], 'result': {'turn': {'id': t2}}})
                stxt = m2['params']['input'][0]['text']
                reply('both:' + stxt.replace('\n', '|'), 'both')
                out({'method': 'item/agentMessage/delta', 'params': {'delta': 'both:' + stxt.replace('\n', '|')}})
                out({'method': 'item/completed', 'params': {'item': {'type': 'agentMessage', 'text': 'both:' + stxt.replace('\n', '|')}}})
                out({'method': 'turn/completed', 'params': {'turn': {'id': t2, 'status': 'completed'}}}); continue
            if 'STEERREFUSE' in t:
                out({'method': 'item/agentMessage/delta', 'params': {'delta': 'first'}})
                log(ev='waiting'); s = inp()
                assert s.get('method') == 'turn/steer', s
                out({'method': 'item/completed', 'params': {'item': {'type': 'agentMessage', 'text': 'first'}}})
                done('completed')
                out({'id': s['id'], 'error': {'code': -32000, 'message': 'no active turn'}})
                m2 = inp()
                assert m2.get('method') == 'turn/start', m2
                t2 = 'tu-%d' % m2['id']
                out({'id': m2['id'], 'result': {'turn': {'id': t2}}})
                stxt = m2['params']['input'][0]['text']
                reply('recovered:' + stxt, 'recovered')
                out({'method': 'item/agentMessage/delta', 'params': {'delta': 'recovered:' + stxt}})
                out({'method': 'item/completed', 'params': {'item': {'type': 'agentMessage', 'text': 'recovered:' + stxt}}})
                out({'method': 'turn/completed', 'params': {'turn': {'id': t2, 'status': 'completed'}}}); continue
            if 'STEER' in t:
                out({'method': 'item/agentMessage/delta', 'params': {'delta': 'working...'}})
                log(ev='waiting'); s = inp()
                assert s.get('method') == 'turn/steer' and s['params']['expectedTurnId'] == turn, s
                stxt = s['params']['input'][0]['text']
                out({'id': s['id'], 'result': {'turnId': turn}})
                reply('working... -> ' + stxt, 'steered')
                out({'method': 'item/agentMessage/delta', 'params': {'delta': ' -> ' + stxt}})
                out({'method': 'item/completed', 'params': {'item': {'type': 'agentMessage', 'text': 'working... -> ' + stxt}}})
                done('completed'); continue
            if 'MID_HO' in t and starts_count() == 1:
                out({'method': 'thread/tokenUsage/updated', 'params': {'tokenUsage': {'last': {'inputTokens': n}, 'total': {'inputTokens': 500, 'cachedInputTokens': 100, 'outputTokens': 20}, 'modelContextWindow': WIN}}})
                out({'method': 'item/completed', 'params': {'item': {'type': 'commandExecution', 'command': 'echo step1', 'aggregatedOutput': 'step1-ok'}}})
                c = inp()
                assert c.get('method') == 'turn/interrupt', c
                out({'id': c['id'], 'result': {}})
                done('interrupted')
                continue
            if 'SLOW' in t:
                out({'method': 'item/agentMessage/delta', 'params': {'delta': 'partial'}})
                log(ev='waiting'); c = inp(); out({'id': c['id'], 'result': {}}); done('interrupted'); continue
            if 'TOOL' in t or 'BIG' in t:
                o = 'A' * 20000 + 'B' * 20000 if 'BIG' in t else 'file.txt\n'
                out({'method': 'item/completed', 'params': {'item': {'type': 'commandExecution', 'command': 'ls', 'aggregatedOutput': o}}})
                out({'method': 'item/completed', 'params': {'item': {'type': 'webSearch', 'query': 'weather'}}})
            if 'MULTI' in t:
                for x in ('First.', 'Second'): out({'method': 'item/completed', 'params': {'item': {'type': 'agentMessage', 'text': x}}})
            if 'THINK' in t:
                out({'method': 'item/reasoning/summaryTextDelta', 'params': {'delta': 'step 1'}})
                out({'method': 'item/reasoning/summaryPartAdded', 'params': {'summaryIndex': 1}})
                out({'method': 'item/reasoning/summaryTextDelta', 'params': {'delta': 'step 2'}})
            if 'STUBBORN' in t: stubborn = True
            if not stubborn:
                reply('Hello from codex', 'ok')
            for d in ('Hello ', 'from codex'): out({'method': 'item/agentMessage/delta', 'params': {'delta': d}})
            out({'method': 'item/completed', 'params': {'item': {'type': 'agentMessage', 'text': 'Hello from codex'}}})
            out({'method': 'thread/tokenUsage/updated', 'params': {'tokenUsage': {
                'last': {'inputTokens': n},
                'total': {'inputTokens': n * 5, 'cachedInputTokens': n * 3, 'outputTokens': 23},
                'modelContextWindow': WIN or None}}})
            done('completed')

def agy():
    while True:
        m = inp(); meth, mid = m.get('method'), m.get('id')
        def ok(r): out({'jsonrpc': '2.0', 'id': mid, 'result': r})
        def upd(u): out({'jsonrpc': '2.0', 'method': 'session/update', 'params': {'sessionId': 's-1', 'update': u}})
        if meth == 'initialize':
            if os.environ.get('FAKE_HS_HANG'): hang()
            ok({'protocolVersion': 1})
        elif meth == 'session/new': ok({'sessionId': 's-1'})
        elif meth == 'session/set_model': ok({})
        elif meth == 'session/prompt':
            t = m['params']['prompt'][0]['text']; n = ctx_of(t)
            out({'jsonrpc': '2.0', 'id': 500, 'method': 'session/request_permission', 'params': {'options': [
                {'optionId': 'rej', 'kind': 'reject_once'}, {'optionId': 'yes', 'kind': 'allow_once'}]}}); inp()
            out({'jsonrpc': '2.0', 'id': 501, 'method': 'fs/read_text_file', 'params': {}}); inp()
            if 'HANG' in t: hang()
            if 'CRASHONCE' in t:
                if starts_count() == 1:
                    upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'c1', 'status': 'completed', 'name': 'Bash',
                         'rawInput': {'command': 'step1'}, 'rawOutput': {'output': 'step1-ok'}})
                    log(ev='crash'); os._exit(1)
            elif 'CRASH' in t: log(ev='crash'); os._exit(1)
            if 'ERRONCE' in t and starts_count() == 1:
                out({'jsonrpc': '2.0', 'id': mid, 'error': {'code': -32000, 'message': 'backend_error'}}); continue
            if 'STEERERR' in t:
                upd({'sessionUpdate': 'agent_message_chunk', 'content': {'type': 'text', 'text': 'part1'}})
                log(ev='waiting'); s = inp()
                out({'jsonrpc': '2.0', 'id': s['id'], 'error': {'code': -32000, 'message': 'busy'}})
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'ct1', 'status': 'completed', 'name': 'Bash',
                     'rawInput': {'command': 'true'}, 'rawOutput': {'output': 'ok'}})
                reply('part2', 'steererr')
                upd({'sessionUpdate': 'agent_message_chunk', 'content': {'type': 'text', 'text': 'part2'}})
                ok({'stopReason': 'end_turn', 'usage': {'inputTokens': 5, 'cachedReadTokens': 0, 'cachedWriteTokens': 0, 'outputTokens': 2}})
                continue
            if 'STEER' in t:
                upd({'sessionUpdate': 'agent_message_chunk', 'content': {'type': 'text', 'text': 'working...'}})
                log(ev='waiting'); s = inp()
                assert s.get('method') == 'session/prompt', s
                stxt = s['params']['prompt'][0]['text']
                ok({'stopReason': 'end_turn', 'usage': {'inputTokens': 10, 'cachedReadTokens': 2, 'cachedWriteTokens': 0, 'outputTokens': 3}})
                reply('working... -> ' + stxt, 'steered')
                upd({'sessionUpdate': 'agent_message_chunk', 'content': {'type': 'text', 'text': ' -> ' + stxt}})
                out({'jsonrpc': '2.0', 'id': s['id'], 'result': {'stopReason': 'end_turn',
                     'usage': {'inputTokens': 20, 'cachedReadTokens': 4, 'cachedWriteTokens': 0, 'outputTokens': 7}}})
                continue
            if 'MID_HO' in t and starts_count() == 1:
                upd({'sessionUpdate': 'usage_update', 'used': n, 'size': WIN})
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'mh1', 'status': 'completed', 'name': 'Bash',
                     'rawInput': {'command': 'echo step1'}, 'rawOutput': {'output': 'step1-ok'}})
                c = inp()
                assert c.get('method') == 'session/cancel', c
                ok({'stopReason': 'cancelled', 'usage': {'inputTokens': 100, 'cachedReadTokens': 0, 'cachedWriteTokens': 0, 'outputTokens': 10}})
                continue
            if 'SLOW' in t:
                upd({'sessionUpdate': 'agent_message_chunk', 'content': {'type': 'text', 'text': 'partial'}})
                log(ev='waiting'); inp(); ok({'stopReason': 'cancelled'}); continue
            if 'TOOL' in t or 'BIG' in t:
                o = 'A' * 20000 + 'B' * 20000 if 'BIG' in t else 'file.txt'
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'c1', 'status': 'in_progress'})
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'c1', 'status': 'completed', 'name': 'Bash',
                     'rawInput': {'command': 'ls'}, 'rawOutput': {'output': o}})
            if 'AGYNAMES' in t:
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'c2', 'status': 'completed', 'name': 'run_command',
                     'rawInput': {'CommandLine': 'echo hi', 'WaitMsBeforeAsync': 500}, 'rawOutput': {'output': 'hi\n'}})
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'c3', 'status': 'failed', 'name': 'search_web',
                     'rawInput': {'query': 'minar'}, 'rawOutput': 'no results'})
            if 'THINK' in t:
                upd({'sessionUpdate': 'agent_thought_chunk', 'content': {'type': 'text', 'text': 'gemini '}})
                upd({'sessionUpdate': 'agent_thought_chunk', 'content': {'type': 'text', 'text': 'reasoning summary'}})
            reply('Hello from agy', 'ok')
            for d in ('Hello ', 'from agy'):
                upd({'sessionUpdate': 'agent_message_chunk', 'content': {'type': 'text', 'text': d}})
            upd({'sessionUpdate': 'usage_update', 'used': n, 'size': WIN})
            ok({'stopReason': 'end_turn', 'usage': {
                'inputTokens': n, 'cachedReadTokens': n * 6, 'cachedWriteTokens': n * 2, 'outputTokens': 11, 'totalTokens': n * 9 + 11}})

def vibe_acp():
    cfg_id = os.environ.get('FAKE_ACP_MODEL_CFG', 'model')
    while True:
        m = inp(); meth, mid = m.get('method'), m.get('id')
        def ok(r): out({'jsonrpc': '2.0', 'id': mid, 'result': r})
        def upd(u): out({'jsonrpc': '2.0', 'method': 'session/update', 'params': {'sessionId': 'v-1', 'update': u}})
        if meth == 'initialize':
            if os.environ.get('FAKE_HS_HANG'): hang()
            ok({'protocolVersion': 1})
        elif meth == 'session/new':
            # Mirror real mistral-vibe: sends an initial usage_update before returning NewSessionResponse
            upd({'sessionUpdate': 'usage_update', 'used': 0, 'size': WIN})
            ok({'sessionId': 'v-1',
                'modes': {'currentModeId': 'default', 'availableModes': [{'id': 'default', 'name': 'Default'}]},
                'configOptions': [{'id': cfg_id, 'name': 'Model', 'category': 'model', 'type': 'select',
                                   'currentValue': 'devstral-2', 'options': []}]})
        elif meth == 'session/set_config_option': ok({'configOptions': []})
        elif meth == 'session/set_model':
            out({'jsonrpc': '2.0', 'id': mid, 'error': {'code': -32601, 'message': 'session/set_model not supported'}})
        elif meth == 'session/prompt':
            t = m['params']['prompt'][0]['text']; n = ctx_of(t)
            out({'jsonrpc': '2.0', 'id': 600, 'method': 'session/request_permission', 'params': {'options': [
                {'optionId': 'allow_once', 'kind': 'allow_once'},
                {'optionId': 'allow_always', 'kind': 'allow_always'},
                {'optionId': 'allow_always_permanent', 'kind': 'allow_always'},
                {'optionId': 'reject_once', 'kind': 'reject_once'}]}}); inp()
            if 'VIBE_TOOLS' in t:
                # 1. Two-phase tool_call -> in_progress -> completed with title=None, rawInput=None (real vibe-acp shape)
                upd({'sessionUpdate': 'tool_call', 'toolCallId': 'vt1', 'title': 'bash: ls', 'kind': 'execute',
                     'status': 'pending', 'rawInput': {'command': 'ls -la'}})
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'vt1', 'kind': 'execute',
                     'status': 'in_progress', 'title': None, 'rawInput': None})
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'vt1', 'kind': 'execute',
                     'status': 'completed', 'title': None, 'rawInput': None,
                     'rawOutput': {'stdout': 'a.txt\n', 'stderr': '', 'returncode': 0}})
                # 2. Streaming rawInput filled on in_progress + content-only output (rawOutput=None)
                upd({'sessionUpdate': 'tool_call', 'toolCallId': 'vt2', 'title': 'read_file', 'kind': 'read',
                     'status': 'pending', 'rawInput': {}})
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'vt2', 'status': 'in_progress',
                     'rawInput': {'command': 'cat README.md'}})
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'vt2', 'status': 'completed',
                     'rawOutput': None, 'content': [{'type': 'content', 'content': {'type': 'text', 'text': 'readme body'}}]})
                # 3. Single-shot completed tool_call
                upd({'sessionUpdate': 'tool_call', 'toolCallId': 'vt3', 'title': 'search_web', 'kind': 'search',
                     'status': 'completed', 'rawInput': {'query': 'acp spec'}, 'rawOutput': 'spec-ok'})
                # 4. F1 regression: pending tool_call with scalar rawInput (42) followed by update without rawInput
                upd({'sessionUpdate': 'tool_call', 'toolCallId': 'vt4', 'title': 'scalar_t', 'kind': 'other',
                     'status': 'pending', 'rawInput': 42})
                upd({'sessionUpdate': 'tool_call_update', 'toolCallId': 'vt4', 'status': 'completed', 'rawOutput': 'x'})
                # 5. P3-1 regression: stray JSON-RPC response with unrelated id must not end turn early
                out({'jsonrpc': '2.0', 'id': 999999, 'result': {'stopReason': 'end_turn'}})
            if 'VIBE_STEER_REJECT' in t:
                upd({'sessionUpdate': 'agent_message_chunk', 'content': {'type': 'text', 'text': 'working'}})
                log(ev='waiting')
                s = inp()
                assert s.get('method') == 'session/prompt', s
                out({'jsonrpc': '2.0', 'id': s['id'], 'error': {'code': -32000, 'message': 'TurnAlreadyRunning'}})
                ok({'stopReason': 'end_turn'})
                continue
            if 'OPEN_TOOL_CANCEL' in t:
                upd({'sessionUpdate': 'tool_call', 'toolCallId': 'vopen', 'title': 'bash: sleep', 'kind': 'execute',
                     'status': 'in_progress', 'rawInput': {'command': 'sleep 30'}})
                log(ev='waiting'); inp(); ok({'stopReason': 'cancelled'}); continue
            reply('Hello from vibe', 'ok')
            upd({'sessionUpdate': 'agent_thought_chunk', 'content': {'type': 'text', 'text': 'vibe thought'}})
            upd({'sessionUpdate': 'agent_message_chunk', 'content': {'type': 'text', 'text': 'Hello from vibe'}})
            upd({'sessionUpdate': 'usage_update', 'used': n, 'size': WIN})
            ok({'stopReason': 'end_turn', 'usage': {
                'inputTokens': n, 'cachedReadTokens': 0, 'cachedWriteTokens': 0, 'outputTokens': 9}})

{'claude': claude, 'codex': codex, 'agy': agy, 'vibe-acp': vibe_acp}[drv]()
'''


class Box:
    """Temporary HOME + PATH with fake agents, and helpers to run minar."""

    def __init__(self, **env):
        self.tmp = tempfile.TemporaryDirectory()
        d = os.path.realpath(self.tmp.name)
        self.home, bindir, self.log = os.path.join(d, 'home'), os.path.join(d, 'bin'), os.path.join(d, 'fake.log')
        self.cwd = os.path.join(d, 'work')
        for p in (self.home, bindir, self.cwd): os.makedirs(p)
        fake = os.path.join(bindir, 'fake.py')
        with open(fake, 'w') as f: f.write('#!' + sys.executable + '\n' + FAKE)
        os.chmod(fake, 0o755)
        for n in ('claude', 'codex', 'agy', 'vibe-acp'): os.symlink(fake, os.path.join(bindir, n))
        self.env = dict(os.environ, HOME=self.home, PATH=bindir + ':/usr/bin:/bin', FAKE_LOG=self.log, MY_VAR='kept')
        for k in ('DISABLE_AUTO_COMPACT', 'AGY_CLI_AUTO_COMPACT_OVERRIDE'): self.env.pop(k, None)
        self.env.update(env)
        self.minar = os.path.join(self.home, '.minar')

    def close(self): self.tmp.cleanup()

    def run(self, *args, stdin=''):
        p = subprocess.run([MINAR, *args], input=stdin, capture_output=True, text=True, env=self.env,
                           cwd=self.cwd, timeout=60)
        assert_clean(p.stderr)
        return p

    def popen(self, *args):
        return subprocess.Popen([MINAR, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, env=self.env, cwd=self.cwd)

    def rpc_turn(self, text, *args, allow_stderr=False):
        req = json.dumps({'jsonrpc': '2.0', 'id': 1, 'method': 'turn', 'params': {'text': text}}) + '\n'
        p = self.run('--rpc', *args, stdin=req)
        assert p.returncode == 0, p.stderr
        if not allow_stderr: assert p.stderr == '', p.stderr
        frames = [json.loads(l) for l in p.stdout.splitlines() if l.strip()]
        res = [x for x in frames if x.get('id') == 1]
        assert len(res) == 1, frames
        return res[0]['result'], frames

    def events(self, **match):
        if not os.path.exists(self.log): return []
        with open(self.log) as f: evs = [json.loads(l) for l in f]
        return [e for e in evs if all(e.get(k) == v for k, v in match.items())]

    def wait_ev(self, n=1, timeout=20, pump=None, **match):
        end = time.time() + timeout
        while time.time() < end:
            if pump: pump()
            if len(self.events(**match)) >= n: return
            time.sleep(0.02)
        raise AssertionError('timeout waiting for %r (events=%r)' % (match, self.events()))

    def starts(self): return self.events(ev='start')

    def prompts(self, pid=None):
        """User-turn texts each fake process received, in order."""
        res = []
        for e in self.events(ev='recv'):
            m = e['msg']
            if pid and e['pid'] != pid: continue
            if m.get('type') == 'user': res.append(m['message']['content'][0]['text'])
            elif m.get('method') == 'turn/start': res.append(m['params']['input'][0]['text'])
            elif m.get('method') == 'session/prompt': res.append(m['params']['prompt'][0]['text'])
        return res

    def sessions(self):
        d = os.path.join(self.minar, 'sessions')
        return sorted(os.listdir(d))

    def records(self, sid=None):
        name = sid + '.jsonl' if sid else self.sessions()[0]
        with open(os.path.join(self.minar, 'sessions', name)) as f: return [json.loads(l) for l in f]


def assert_clean(stderr):
    for bad in ('AddressSanitizer', 'LeakSanitizer', 'runtime error:'):
        assert bad not in stderr, stderr


class T(unittest.TestCase):
    def setUp(self): self.b = Box()
    def tearDown(self): self.b.close()

    def repl(self, lines, *args, b=None):
        p = (b or self.b).run(*args, stdin=''.join(l + '\n' for l in lines))
        self.assertEqual(p.returncode, 0, p.stderr)
        return p

    # --- three drivers, resident multi-turn protocol ---

    def test_claude_protocol(self):
        p = self.repl(['PAR', 'BIG CTX=5000', '/status', '/quit'])
        b = self.b
        self.assertEqual(len(b.starts()), 1)
        st = b.starts()[0]
        for a in ('-p', '--input-format', 'stream-json', '--include-partial-messages', '--dangerously-skip-permissions',
                  '--strict-mcp-config', '--disable-slash-commands', '--no-chrome'):
            self.assertIn(a, st['argv'])
        self.assertEqual(st['argv'][st['argv'].index('--tools') + 1], 'Bash,WebSearch')
        self.assertEqual(st['argv'][st['argv'].index('--setting-sources') + 1], '')
        self.assertNotIn('--model', st['argv'])
        self.assertEqual(st['env'], {'DISABLE_AUTO_COMPACT': '1', 'AGY_CLI_AUTO_COMPACT_OVERRIDE': '1000000', 'MY_VAR': 'kept'})
        pr = b.prompts()
        self.assertTrue(pr[0].startswith('[minar] Session ') and pr[0].endswith('---\nPAR'), pr[0])
        self.assertEqual(pr[1], 'BIG CTX=5000')
        self.assertEqual(p.stdout.count('Hello from claude'), 2, p.stdout)   # streamed once, not repeated
        self.assertIn('ctx 5000 handoff at 750000 window 1000000', p.stderr)
        r = b.records()
        self.assertEqual([x['t'] for x in r], ['meta', 'user', 'tool', 'tool', 'host', 'host', 'assistant', 'user', 'tool', 'host', 'host', 'assistant'])
        self.assertEqual(r[0]['driver'], 'claude'); self.assertIsNone(r[0]['model']); self.assertEqual(r[0]['cwd'], b.cwd)
        self.assertEqual((r[2]['name'], r[2]['in'], r[2]['out']), ('WebSearch', 'q two', 'two-out'))
        self.assertEqual((r[3]['name'], r[3]['in'], r[3]['out']), ('Bash', 'echo one', 'one-out'))
        self.assertEqual((r[4]['tool'], r[4]['arg']), ('post', 'Hello from claude'))
        self.assertEqual((r[5]['tool'], r[5]['arg']), ('done', 'ok'))
        self.assertEqual((r[6]['text'], r[6]['ctx']), ('Hello from claude', 100))
        big = r[8]['out']
        self.assertEqual(big, 'A' * 16384 + '\n...[omitted 7232 bytes]...\n' + 'B' * 16384)
        self.assertEqual(r[11]['ctx'], 5000)
        self.assertEqual(len(b.events(ev='eof')), 1)    # /quit closed stdin

    def test_env_override_kept(self):
        b = Box(DISABLE_AUTO_COMPACT='0', AGY_CLI_AUTO_COMPACT_OVERRIDE='5')
        try:
            b.run(stdin='hi\n')
            self.assertEqual(b.starts()[0]['env']['DISABLE_AUTO_COMPACT'], '0')
            self.assertEqual(b.starts()[0]['env']['AGY_CLI_AUTO_COMPACT_OVERRIDE'], '5')
        finally: b.close()

    def test_codex_protocol(self):
        p = self.repl(['TOOL', 'BIG CTX=777', '/status', '/quit'], '--driver', 'codex')
        b = self.b
        st = b.starts()
        self.assertEqual(len(st), 1)
        self.assertEqual(st[0]['argv'][:3], ['app-server', '--listen', 'stdio://'])
        for f in ('apps', 'plugins', 'browser_use', 'computer_use', 'image_generation', 'view_image', 'goals',
                  'multi_agent', 'sleep_tool', 'tool_suggest'):
            self.assertIn(f, st[0]['argv'])
        msgs = [e['msg'] for e in b.events(ev='recv')]
        self.assertEqual([m.get('method') for m in msgs[:3]], ['initialize', 'initialized', 'thread/start'])
        self.assertNotIn('jsonrpc', msgs[0])
        ts = msgs[2]['params']
        self.assertEqual((ts['approvalPolicy'], ts['sandbox'], ts['config'], ts['cwd']),
                         ('never', 'danger-full-access', {'web_search': 'live'}, b.cwd))
        self.assertNotIn('model', ts)
        rev = [m for m in msgs if m.get('id') == 900]
        self.assertEqual(len(rev), 2)
        self.assertTrue(all(m['error']['code'] == -32601 and 'method' not in m for m in rev))
        self.assertTrue(all(m['params']['threadId'] == 'th-1' for m in msgs if m.get('method') == 'turn/start'))
        self.assertEqual(p.stdout.count('Hello from codex'), 2, p.stdout)
        self.assertIn('ctx 777 handoff at 750000 window 1000000', p.stderr)
        r = b.records()
        self.assertEqual([x['t'] for x in r], ['meta', 'user', 'tool', 'tool', 'host', 'host', 'assistant', 'user', 'tool', 'tool', 'host', 'host', 'assistant'])
        self.assertEqual((r[2]['name'], r[2]['in'], r[2]['out']), ('Bash', 'ls', 'file.txt\n'))
        self.assertEqual((r[3]['name'], r[3]['in']), ('WebSearch', 'weather'))
        self.assertEqual(len(r[8]['out']), 32768 + len('\n...[omitted 7232 bytes]...\n'))
        self.assertEqual((r[6]['text'], r[6]['ctx'], r[12]['ctx']), ('Hello from codex', 100, 777))

    def test_codex_model(self):
        self.b.run('--driver', 'codex', '--model', 'gpt-x', stdin='hi\n')
        ts = [e['msg'] for e in self.b.events(ev='recv') if e['msg'].get('method') == 'thread/start'][0]
        self.assertEqual(ts['params']['model'], 'gpt-x')

    def test_agy_protocol(self):
        p = self.repl(['TOOL', 'BIG CTX=4242', '/status', '/quit'], '--driver', 'agy', '--model', 'gem-9')
        b = self.b
        self.assertEqual(len(b.starts()), 1)
        self.assertEqual(b.starts()[0]['argv'], ['acp', '--dangerously-skip-permissions', '--disable-telemetry'])
        msgs = [e['msg'] for e in b.events(ev='recv')]
        self.assertTrue(all(m.get('jsonrpc') == '2.0' for m in msgs))
        self.assertEqual([m.get('method') for m in msgs[:3]], ['initialize', 'session/new', 'session/set_model'])
        self.assertEqual(msgs[0]['params']['protocolVersion'], 1)
        self.assertEqual(msgs[1]['params'], {'cwd': b.cwd, 'mcpServers': []})
        self.assertEqual(msgs[2]['params'], {'sessionId': 's-1', 'modelId': 'gem-9'})
        perm = [m for m in msgs if m.get('id') == 500]
        self.assertEqual([m['result']['outcome'] for m in perm], [{'outcome': 'selected', 'optionId': 'yes'}] * 2)
        other = [m for m in msgs if m.get('id') == 501]
        self.assertTrue(len(other) == 2 and all(m['error']['code'] == -32601 for m in other))
        self.assertEqual(p.stdout.count('Hello from agy'), 2, p.stdout)
        self.assertIn('ctx 4242 handoff at 750000 window 1000000', p.stderr)
        r = b.records()
        self.assertEqual([x['t'] for x in r], ['meta', 'user', 'tool', 'host', 'host', 'assistant', 'user', 'tool', 'host', 'host', 'assistant'])
        self.assertEqual(r[0]['model'], 'gem-9')
        self.assertEqual((r[2]['name'], r[2]['in'], r[2]['out']), ('Bash', 'ls', 'file.txt'))
        self.assertIn('[omitted 7232 bytes]', r[7]['out'])
        self.assertEqual((r[5]['text'], r[10]['ctx']), ('Hello from agy', 4242))

    def test_agy_no_model(self):
        self.b.run('--driver', 'agy', stdin='hi\n')
        self.assertNotIn('session/set_model', [e['msg'].get('method') for e in self.b.events(ev='recv')])

    def test_text_blocks_joined_by_newline(self):
        for d in ('claude', 'codex'):
            b = Box()
            try:
                p = b.run('--driver', d, stdin='MULTI\n')
                self.assertEqual(p.returncode, 0, p.stderr)
                a = [r for r in b.records() if r['t'] == 'assistant'][0]
                self.assertEqual(a['text'], 'First.\nSecond\nHello from ' + d)
            finally: b.close()

    def test_agy_tool_names(self):
        self.b.run('--driver', 'agy', stdin='AGYNAMES\n')
        tools = [(r['name'], r['in'], r['out']) for r in self.b.records() if r['t'] == 'tool']
        self.assertEqual(tools, [('Bash', 'echo hi', 'hi\n'), ('WebSearch', 'minar', 'no results')])

    def test_failed_turn_without_text(self):
        p = self.b.popen()
        p.stdin.write('CRASH\n'); p.stdin.flush()
        self.b.wait_ev(ev='crash')
        time.sleep(0.25)
        p.send_signal(signal.SIGINT)
        _, err = p.communicate(timeout=5)
        assert_clean(err)
        self.assertEqual(p.returncode, 0)
        self.assertIn('claude exited', err)
        self.assertIn('retry cancelled', err)
        self.assertEqual([r['t'] for r in self.b.records()], ['meta', 'user'])

    # --- automatic handoff (pure pointer) ---

    def check_handoff(self, b, first_n, sid):
        st = b.starts()
        self.assertEqual(len(st), 2)
        p1, p2 = st[0]['pid'], st[1]['pid']
        self.assertEqual(len(b.prompts(p1)), first_n)
        self.assertTrue(b.events(ev='eof', pid=p1), 'old process not closed')
        new = b.prompts(p2)[0]
        path = os.path.join(b.minar, 'sessions', sid + '.jsonl')
        self.assertTrue(new.startswith('[minar] New context window for session %s. Cwd: %s. Transcript: %s ' % (sid, b.cwd, path)), new)
        self.assertNotIn('summar', new.lower())

    def test_handoff_ratio_all_drivers(self):
        for d in ('claude', 'codex', 'agy'):
            b = Box(FAKE_WIN='1000')
            try:
                p = self.repl(['CTX=749', 'CTX=750', 'next'], '--driver', d, '--handoff-at', '0.75', b=b)
                self.check_handoff(b, 2, b.sessions()[0][:-6])
                self.assertIn('ctx 750 >= 750', p.stderr)
            finally: b.close()

    def test_handoff_absolute(self):
        b = Box(FAKE_WIN='1000000')
        try:
            self.repl(['CTX=999', 'CTX=1000', 'next'], '--handoff-at', '1000', b=b)
            self.check_handoff(b, 2, b.sessions()[0][:-6])
        finally: b.close()

    def test_handoff_at_one_is_absolute(self):
        b = Box(FAKE_WIN='1000000')
        try:
            p = self.repl(['CTX=0', 'CTX=1', 'next'], '--driver', 'codex', '--handoff-at', '1', b=b)
            self.check_handoff(b, 2, b.sessions()[0][:-6])
            self.assertIn('ctx 1 >= 1', p.stderr)
        finally: b.close()

    def test_handoff_window_fallback(self):
        b = Box(FAKE_WIN='0')     # no window reported: 200000 * 0.75
        try:
            p = self.repl(['CTX=149999', 'CTX=150000', 'next'], b=b)
            self.check_handoff(b, 2, b.sessions()[0][:-6])
            self.assertIn('ctx 150000 >= 150000', p.stderr)
        finally: b.close()

    def test_context_window_env(self):
        # 1. Overrides driver-reported window (FAKE_WIN=1000000 -> 10000 -> handoff at 7500)
        b = Box(FAKE_WIN='1000000', MINAR_CONTEXT_WINDOW='10000')
        try:
            p = self.repl(['/status', 'CTX=7499', 'CTX=7500', 'next'], b=b)
            self.assertIn('handoff at 7500 window 10000', p.stderr)
            self.check_handoff(b, 2, b.sessions()[0][:-6])
            self.assertIn('ctx 7500 >= 7500', p.stderr)
        finally: b.close()
        # 2. Applies immediately on --driver openai in --rpc ready/status (even before turn 1)
        b2 = Box(MINAR_CONTEXT_WINDOW='128000')
        try:
            p2 = subprocess.run([MINAR, '--rpc', '--driver', 'openai', '--model', 'm'],
                                input='{"jsonrpc":"2.0","id":1,"method":"status"}\n',
                                text=True, capture_output=True, env=b2.env, cwd=b2.cwd, timeout=10)
            self.assertEqual(p2.returncode, 0, p2.stderr)
            frames = [json.loads(l) for l in p2.stdout.splitlines() if l.strip()]
            rdy = [f['params'] for f in frames if f.get('method') == 'event' and f['params'].get('type') == 'ready'][0]
            st = [f['result'] for f in frames if f.get('id') == 1][0]
            for obj in (rdy, st):
                self.assertEqual(obj['window'], 128000)
                self.assertEqual(obj['handoff_at'], 96000)
        finally: b2.close()
        # 3. Invalid MINAR_CONTEXT_WINDOW is ignored and falls back cleanly
        for bad in ('0', '-100', '128k', '99999999999999999999999'):
            b3 = Box(MINAR_CONTEXT_WINDOW=bad)
            try:
                p3 = subprocess.run([MINAR, '--rpc', '--driver', 'openai', '--model', 'm'],
                                    input='{"jsonrpc":"2.0","id":1,"method":"status"}\n',
                                    text=True, capture_output=True, env=b3.env, cwd=b3.cwd, timeout=10)
                self.assertEqual(p3.returncode, 0, p3.stderr)
                st = [json.loads(l)['result'] for l in p3.stdout.splitlines() if '"id":1' in l or '"id": 1' in l][0]
                self.assertEqual(st['window'], 0)
                self.assertEqual(st['handoff_at'], 150000)
            finally: b3.close()

    # --- REPL commands, -p, --resume ---

    def test_handoff_switch_status_quit(self):
        p = self.repl(['a', '/handoff', 'b', '/switch codex m1', 'c', '/status', '/quit', 'NOT_SENT'])
        b = self.b
        st = b.starts()
        self.assertEqual([s['drv'] for s in st], ['claude', 'claude', 'codex'])
        sid = b.sessions()[0][:-6]
        self.assertTrue(b.prompts(st[0]['pid'])[0].startswith('[minar] Session %s.' % sid))
        for s, want in ((st[1], 'b'), (st[2], 'c')):
            pr = b.prompts(s['pid'])
            self.assertEqual(len(pr), 1)
            self.assertTrue(pr[0].startswith('[minar] New context window for session ' + sid) and pr[0].endswith('---\n' + want))
        self.assertEqual(len(b.events(ev='eof')), 3)
        self.assertIn('driver codex model m1', p.stderr)
        self.assertIn('session ' + sid, p.stderr)
        meta = [r for r in b.records() if r['t'] == 'meta']
        self.assertEqual([(m['driver'], m['model']) for m in meta], [('claude', None), ('claude', None), ('codex', 'm1')])
        self.assertNotIn('NOT_SENT', ''.join(b.prompts()))

    def test_handoff_with_prompt(self):
        self.repl(['a', '/handoff   b now', '/quit'])
        st = self.b.starts()
        self.assertEqual(len(st), 2)
        self.assertTrue(self.b.events(ev='eof', pid=st[0]['pid']))
        pr = self.b.prompts(st[1]['pid'])
        self.assertTrue(len(pr) == 1 and pr[0].startswith('[minar] New context window') and pr[0].endswith('---\nb now'))

    def test_resume_after_torn_line(self):
        b = self.b
        b.run(stdin='hello\n')
        sid = b.sessions()[0][:-6]
        path = os.path.join(b.minar, 'sessions', sid + '.jsonl')
        with open(path, 'a') as f: f.write('{"t":"us')        # crash mid-write
        self.assertEqual(b.run('--resume', sid, stdin='again\n').returncode, 0)
        with open(path) as f: lines = f.read().split('\n')
        self.assertEqual(lines[5], '{"t":"us')
        self.assertEqual([json.loads(l)['t'] for l in lines[6:] if l], ['meta', 'user', 'host', 'host', 'assistant'])

    def test_print_and_resume(self):
        b = self.b
        p = b.run(stdin='hello\n')
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout, 'Hello from claude\n')
        sid = b.sessions()[0][:-6]
        self.assertIn(sid, p.stderr)
        self.assertEqual(b.events(ev='eof')[0]['pid'], b.starts()[0]['pid'])
        p = b.run('--resume', sid, '--driver', 'agy', stdin='again\n')
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(b.sessions(), [sid + '.jsonl'])
        last = b.prompts(b.starts()[1]['pid'])[0]
        self.assertTrue(last.startswith('[minar] New context window for session ' + sid) and last.endswith('---\nagain'))
        self.assertEqual([r['t'] for r in b.records()], ['meta', 'user', 'host', 'host', 'assistant'] * 2)
        self.assertEqual(b.run('--resume', 'nope', stdin='x\n').returncode, 1)

    def test_missing_binary(self):
        b = self.b
        b.env['PATH'] = '/nonexistent'
        p = b.run('--driver', 'codex', stdin='x\n')
        self.assertIn('failed to start codex', p.stderr)
        res, _ = b.rpc_turn('x', '--driver', 'codex', allow_stderr=True)
        self.assertEqual(res['status'], 'error')

    # --- memory and skills pointers ---

    def test_opening_prompt_paths(self):
        # Bitter Lesson: opening points at digest/projects/skills without reading or injecting them
        os.makedirs(self.b.minar, exist_ok=True)
        with open(os.path.join(self.b.minar, 'digest.md'), 'w') as f:
            f.write('# secret digest content that must NOT be auto-injected\n')
        self.b.run(stdin='go\n')
        pr = self.b.prompts()[-1]
        self.assertIn('~/.minar/digest.md', pr)
        self.assertIn('~/.minar/projects/<name>.md', pr)
        self.assertIn('./.agents/skills/*/SKILL.md (overrides ~/.minar/skills/*/SKILL.md)', pr)
        self.assertNotIn('<memory', pr)
        self.assertNotIn('secret digest content', pr)

    # --- two-stage Ctrl-C ---

    def test_ctrl_c_cancel_reuses_process(self):
        cancel = {'claude': lambda m: m.get('type') == 'control_request' and m['request']['subtype'] == 'interrupt',
                  'codex': lambda m: m.get('method') == 'turn/interrupt' and m['params'] == {'threadId': 'th-1', 'turnId': 'tu-3'},
                  'agy': lambda m: m.get('method') == 'session/cancel' and m['params'] == {'sessionId': 's-1'}}
        for d in ('claude', 'codex', 'agy'):
            b = Box()
            try:
                proc = b.popen('--driver', d)
                proc.stdin.write('SLOW\n'); proc.stdin.flush()
                b.wait_ev(ev='waiting')
                proc.send_signal(signal.SIGINT)
                proc.stdin.write('after\n/quit\n'); proc.stdin.flush()
                out, err = proc.communicate(timeout=30)
                assert_clean(err)
                self.assertEqual(proc.returncode, 0, err)
                self.assertEqual(len(b.starts()), 1, d)
                self.assertTrue(any(cancel[d](e['msg']) for e in b.events(ev='recv')), d)
                self.assertEqual(b.prompts()[1], 'after')
                self.assertNotIn('partial', out)
                self.assertNotIn('partial', err)
                self.assertIn('Hello from ' + d, out)
                self.assertFalse(b.events(ev='sigterm'))
            finally: b.close()

    def test_ctrl_c_twice_sigterm(self):
        for d in ('claude', 'codex', 'agy'):
            b = Box()
            try:
                proc = b.popen('--driver', d)
                proc.stdin.write('HANG\n'); proc.stdin.flush()
                b.wait_ev(ev='waiting')
                n = len(b.events(ev='recv'))
                proc.send_signal(signal.SIGINT)
                b.wait_ev(n + 1, ev='recv')                  # cancel frame arrived, agent ignores it
                proc.send_signal(signal.SIGINT)
                b.wait_ev(ev='sigterm')
                proc.stdin.write('after\n/quit\n'); proc.stdin.flush()
                out, err = proc.communicate(timeout=30)
                assert_clean(err)
                self.assertEqual(proc.returncode, 0, err)
                st = b.starts()
                self.assertEqual(len(st), 2, d)
                self.assertEqual(b.events(ev='sigterm')[0]['pid'], st[0]['pid'])
                self.assertTrue(b.prompts(st[1]['pid'])[0].startswith('[minar] New context window'))
                self.assertIn('Hello from ' + d, out)
            finally: b.close()

    def test_ctrl_c_at_prompt(self):
        b = self.b
        proc = b.popen()
        time.sleep(0.3)
        proc.send_signal(signal.SIGINT)
        time.sleep(0.1)
        proc.stdin.write('hi\n/quit\n'); proc.stdin.flush()
        out, err = proc.communicate(timeout=30)
        assert_clean(err)
        self.assertEqual(proc.returncode, 0)
        self.assertIn('Hello from claude', out)

    def test_version_flag(self):
        r = subprocess.run([MINAR, '--version'], capture_output=True, text=True, timeout=10)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertRegex(r.stdout.strip(), r'^minar \S+$')

    def test_source_flag(self):
        import shutil
        # Copy binary to an isolated temp dir without minar.c to prove source is embedded
        td = tempfile.mkdtemp(prefix='minar-src-')
        try:
            copied = os.path.join(td, 'minar-copy')
            shutil.copy2(MINAR, copied)
            r = subprocess.run([copied, '--source'], cwd=td, capture_output=True, text=True, timeout=10)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'minar.c')) as f:
                raw = f.read()
            self.assertGreater(len(r.stdout), 5000)
            self.assertLess(len(r.stdout), len(raw))
            self.assertNotIn('/* minar:', r.stdout)
            self.assertIn('handoff_at', r.stdout)
            self.assertIn('sess_path', r.stdout)
        finally:
            shutil.rmtree(td, ignore_errors=True)
        # Also verify opening header tells the agent about --source
        r2 = self.b.run(stdin='hi\n')
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertIn('--source', self.b.prompts()[0])

    def test_unknown_slash_command_rejected(self):
        r = self.b.run(stdin='/unknown\n/handof typo\n/status   \nhello\n/quit  \n')
        assert_clean(r.stderr)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('unknown command: /unknown', r.stderr)
        self.assertIn('unknown command: /handof', r.stderr)
        self.assertIn('handoff at 75% window (pending)', r.stderr)
        self.assertIn('tokens input 0 cached 0 output 0', r.stderr)
        # Only 'hello' should reach the agent
        self.assertEqual(len(self.b.prompts()), 1)
        self.assertTrue(self.b.prompts()[0].endswith('---\nhello'))

    def test_pty_interactive_editline(self):
        import pty, select
        master, slave = pty.openpty()
        env = self.b.env.copy()
        env['TERM'] = 'xterm-256color'
        env['LANG'] = 'C.UTF-8'
        proc = subprocess.Popen([MINAR], stdin=slave, stdout=slave, stderr=slave, env=env, close_fds=True)
        os.close(slave)
        buf = bytearray()
        def drain(wait_for=None, timeout=5.0, since=0):
            end = time.time() + timeout
            while time.time() < end:
                r, _, _ = select.select([master], [], [], 0.05)
                if r:
                    try:
                        chunk = os.read(master, 4096)
                        if not chunk: break
                        buf.extend(chunk)
                    except OSError:
                        break
                if wait_for and wait_for in buf[since:]:
                    return True
            return wait_for is None or wait_for in buf[since:]
        prompt = '❯'.encode('utf-8')
        try:
            self.assertTrue(drain(prompt), buf.decode('utf-8', 'replace'))
            # Tab-complete /sta -> /status
            p = len(buf)
            os.write(master, b'/sta\t\r')
            self.assertTrue(drain(b'handoff at', since=p), buf.decode('utf-8', 'replace'))
            self.assertTrue(drain(prompt, since=buf.rfind(b'handoff at')), buf.decode('utf-8', 'replace'))
            # Send a prompt with CJK + backspace ('你x\x7f好')
            p = len(buf)
            os.write(master, '你x\x7f好\r'.encode('utf-8'))
            self.assertTrue(drain(b'Hello from claude', since=p), buf.decode('utf-8', 'replace'))
            self.assertTrue(drain(prompt, since=buf.rfind(b'Hello from claude')), buf.decode('utf-8', 'replace'))
            # Ctrl-C at idle prompt must not exit
            time.sleep(0.1)
            os.write(master, b'\x03')
            time.sleep(0.1)
            drain(timeout=0.05)
            # Unknown slash command rejected locally
            p = len(buf)
            os.write(master, b'/bogus\r')
            self.assertTrue(drain(b'unknown command: /bogus', since=p), buf.decode('utf-8', 'replace'))
            self.assertTrue(drain(prompt, since=buf.rfind(b'unknown command: /bogus')), buf.decode('utf-8', 'replace'))
            # Arrow-up recalls '/bogus', twice recalls '你好'
            p = len(buf)
            os.write(master, b'\x1b[A\x1b[A\r')
            self.assertTrue(drain(b'Hello from claude', since=p), buf.decode('utf-8', 'replace'))
            self.assertTrue(drain(prompt, since=buf.rfind(b'Hello from claude')), buf.decode('utf-8', 'replace'))
            os.write(master, b'/quit\r')
            drain(timeout=3.0)
            proc.wait(timeout=10)
        finally:
            os.close(master)
            if proc.poll() is None:
                proc.kill(); proc.wait()
        out = buf.decode('utf-8', 'replace')
        assert_clean(out)
        self.assertEqual(proc.returncode, 0, out)
        # Verify CJK backspace produced '你好' and arrow-up sent it twice
        ps = self.b.prompts()
        self.assertEqual(len(ps), 2, f'prompts={ps!r}\nout={out!r}')
        self.assertTrue(ps[0].endswith('---\n你好'), ps[0])
        self.assertEqual(ps[1], '你好')
        # Verify history persisted to ~/.minar/history
        hist = os.path.join(self.b.home, '.minar', 'history')
        self.assertTrue(os.path.exists(hist))
        with open(hist) as f:
            self.assertIn('/status', f.read())

    def test_status_token_usage(self):
        # Test cumulative input/cached/output across turns, /handoff, and /switch across all 3 drivers
        # claude turn1 (n=100): in=100+200+400=700, cached=400, out=17
        # claude turn2 (n=200): in+=200+400+800=1400 -> 2100, cached+=800 -> 1200, out+=17 -> 34
        # /switch codex, turn3 (n=100): codex total in=500, cached=300, out=23 -> 2600 / 1500 / 57
        # /switch agy, turn4 (n=50): agy in=50+300+100=450, cached=300, out=11 -> 3050 / 1800 / 68
        r = self.b.run(stdin=(
            'CTX=100\n/status\n'
            'CTX=200\n/status\n'
            '/switch codex\nCTX=100\n/status\n'
            '/switch agy\nCTX=50\n/status\n'
            '/quit\n'
        ))
        assert_clean(r.stderr)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(f'cwd {self.b.cwd}', r.stderr)
        tok_lines = [l for l in r.stderr.splitlines() if l.startswith('tokens ')]
        self.assertEqual(tok_lines, [
            'tokens input 700 cached 400 output 17',
            'tokens input 2100 cached 1200 output 34',
            'tokens input 2600 cached 1500 output 57',
            'tokens input 3050 cached 1800 output 68',
        ], tok_lines)

    def test_unknown_slash_word_rejected(self):
        r = self.b.run(stdin='/deploy\nuse deploy skill\n/quit\n')
        assert_clean(r.stderr)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('unknown command: /deploy', r.stderr)
        self.assertEqual(len(self.b.prompts()), 1)

    def test_reasoning_summary_all_drivers(self):
        cases = [
            ('claude', 'plan: check claude', 'Hello from claude'),
            ('codex', 'step 1\nstep 2', 'Hello from codex'),
            ('agy', 'gemini reasoning summary', 'Hello from agy'),
        ]
        for drv, expected_think, expected_ans in cases:
            b = Box()
            try:
                r = b.run('--driver', drv, stdin='THINK\n')
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout.strip(), expected_ans)
                self.assertIn(expected_think, r.stderr)
                recs = b.records()
                asst = [x for x in recs if x['t'] == 'assistant']
                self.assertEqual(len(asst), 1)
                self.assertEqual(asst[0]['text'], expected_ans)
                self.assertNotIn(expected_think, asst[0]['text'])
            finally:
                b.close()

    def test_pty_mid_turn_steer_all_drivers(self):
        import pty, select
        for drv in ('claude', 'codex', 'agy'):
            b = Box()
            try:
                master, slave = pty.openpty()
                env = b.env.copy()
                env['TERM'] = 'xterm-256color'
                env['LANG'] = 'C.UTF-8'
                proc = subprocess.Popen([MINAR, '--driver', drv], stdin=slave, stdout=slave, stderr=slave, env=env, cwd=b.cwd, close_fds=True)
                os.close(slave)
                buf = bytearray()
                def drain(wait_for=None, timeout=5.0):
                    end = time.time() + timeout
                    while time.time() < end:
                        r, _, _ = select.select([master], [], [], 0.05)
                        if r:
                            try:
                                chunk = os.read(master, 4096)
                                if not chunk: break
                                buf.extend(chunk)
                            except OSError:
                                break
                        if wait_for and wait_for in buf:
                            return True
                    return wait_for is None or wait_for in buf
                try:
                    self.assertTrue(drain(('[' + drv + ']').encode()), buf.decode('utf-8', 'replace'))
                    time.sleep(0.1); drain(timeout=0.05)
                    os.write(master, b'STEER task\r')
                    b.wait_ev(ev='waiting', pump=lambda: drain(timeout=0.02))
                    # Type a mid-turn steering message while the agent is blocked
                    prompt = '❯'.encode('utf-8')
                    os.write(master, b'pivot now\r')
                    self.assertTrue(drain(b'-> pivot now'), buf.decode('utf-8', 'replace'))
                    p = buf.rfind(b'-> pivot now')
                    end_p = time.time() + 5.0
                    while prompt not in buf[p:] and time.time() < end_p:
                        drain(timeout=0.05)
                    if drv == 'agy':
                        # Verify both detached + steered usage were summed (10+2+20+4=36, cached 6, out 10)
                        os.write(master, b'/status\r')
                        self.assertTrue(drain(b'tokens input 36 cached 6 output 10'), buf.decode('utf-8', 'replace'))
                        p = buf.rfind(b'tokens input 36 cached 6 output 10')
                        end_p = time.time() + 5.0
                        while prompt not in buf[p:] and time.time() < end_p:
                            drain(timeout=0.05)
                    os.write(master, b'/quit\r')
                    drain(timeout=3.0)
                    proc.wait(timeout=10)
                finally:
                    os.close(master)
                    if proc.poll() is None:
                        proc.kill(); proc.wait()
                out = buf.decode('utf-8', 'replace')
                assert_clean(out)
                self.assertEqual(proc.returncode, 0, f'{drv}: {out}')
                self.assertIn('[minar] steered: pivot now', out)
                recs = b.records()
                users = [x['text'] for x in recs if x['t'] == 'user']
                self.assertEqual(users, ['STEER task', 'pivot now'], drv)
                asst = [x['text'] for x in recs if x['t'] == 'assistant']
                self.assertEqual(asst, ['working... -> pivot now'], drv)
            finally:
                b.close()

    def test_pty_c_locale_no_crash(self):
        import pty, select
        master, slave = pty.openpty()
        env = self.b.env.copy()
        env['LC_ALL'] = 'C'
        env['TERM'] = 'xterm'
        proc = subprocess.Popen([MINAR], stdin=slave, stdout=slave, stderr=slave, env=env, cwd=self.b.cwd, close_fds=True)
        os.close(slave)
        buf = bytearray()
        def drain(wait_for=None, timeout=5.0):
            end = time.time() + timeout
            while time.time() < end:
                r, _, _ = select.select([master], [], [], 0.05)
                if r:
                    try:
                        c = os.read(master, 4096)
                        if not c: break
                        buf.extend(c)
                    except OSError:
                        break
                if wait_for and wait_for in buf: return True
            return wait_for is None or wait_for in buf
        try:
            self.assertTrue(drain(b'>'), buf.decode('latin1'))
            os.write(master, b'/quit\r')
            drain(timeout=2.0)
            proc.wait(timeout=10)
        finally:
            os.close(master)
            if proc.poll() is None: proc.kill(); proc.wait()
        out = buf.decode('latin1')
        assert_clean(out)
        self.assertEqual(proc.returncode, 0, out)

    def test_invalid_utf8_no_hang(self):
        p = subprocess.run([MINAR], input=b'caf\xe9\n', capture_output=True, env=self.b.env, cwd=self.b.cwd, timeout=15)
        err = p.stderr.decode('utf-8', 'replace')
        assert_clean(err)
        self.assertEqual(p.returncode, 0, err)
        self.assertIn(b'Hello from claude', p.stdout)
        recs = self.b.records()
        users = [x['text'] for x in recs if x['t'] == 'user']
        self.assertEqual(users, ['caf\ufffd'])

    def test_nul_in_json_frame(self):
        r = self.b.run(stdin='NULOUT\n')
        self.assertEqual(r.returncode, 0, r.stderr)
        tools = [x for x in self.b.records() if x['t'] == 'tool']
        self.assertEqual(len(tools), 1)
        self.assertEqual(tools[0]['out'], 'ELF\ufffdtail')

    def test_close_child_sigkill_fallback(self):
        b = Box(FAKE_IGNTERM='1')
        try:
            r = b.run(stdin='hi\n')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('Hello from claude', r.stdout)
        finally:
            b.close()

    def test_ctrl_d_after_cancel_exits_once(self):
        import pty, select
        master, slave = pty.openpty()
        env = self.b.env.copy()
        env['TERM'] = 'xterm-256color'
        env['LANG'] = 'C.UTF-8'
        proc = subprocess.Popen([MINAR], stdin=slave, stdout=slave, stderr=slave, env=env, cwd=self.b.cwd, close_fds=True)
        os.close(slave)
        buf = bytearray()
        def drain(wait_for=None, timeout=5.0):
            end = time.time() + timeout
            while time.time() < end:
                r, _, _ = select.select([master], [], [], 0.05)
                if r:
                    try:
                        c = os.read(master, 4096)
                        if not c: break
                        buf.extend(c)
                    except OSError:
                        break
                if wait_for and wait_for in buf: return True
            return wait_for is None or wait_for in buf
        try:
            self.assertTrue(drain(b'[claude]'), buf.decode('utf-8', 'replace'))
            time.sleep(0.1); drain(timeout=0.05)
            os.write(master, b'SLOW\r')
            self.b.wait_ev(ev='waiting', pump=lambda: drain(timeout=0.02))
            proc.send_signal(signal.SIGINT)
            self.assertTrue(drain(b'interrupting'), buf.decode('utf-8', 'replace'))
            p = buf.rfind(b'interrupting')
            end_p = time.time() + 5.0
            while '❯'.encode('utf-8') not in buf[p:] and time.time() < end_p:
                drain(timeout=0.05)
            # Single Ctrl-D must exit immediately (not swallowed by residual intr)
            os.write(master, b'\x04')
            drain(timeout=3.0)
            proc.wait(timeout=10)
        finally:
            os.close(master)
            if proc.poll() is None: proc.kill(); proc.wait()
        out = buf.decode('utf-8', 'replace')
        assert_clean(out)
        self.assertEqual(proc.returncode, 0, out)

    def test_retry_crash_handoff_all_drivers(self):
        for drv in ('claude', 'codex', 'agy'):
            b = Box()
            try:
                r = b.run('--driver', drv, stdin='CRASHONCE do task\n')
                self.assertEqual(r.returncode, 0, f'{drv}: {r.stderr}')
                self.assertIn('retrying in 1s (attempt 1, handoff', r.stderr)
                self.assertEqual(r.stdout.strip(), 'Hello from ' + drv)
                sts = b.starts()
                self.assertEqual(len(sts), 2, drv)
                p2 = b.prompts(sts[1]['pid'])[0]
                self.assertIn('New context window for session', p2)
                self.assertIn('Previous attempt failed.', p2)
                self.assertTrue(p2.endswith('\nCRASHONCE do task'), p2[-80:])
                types = [x['t'] for x in b.records()]
                self.assertEqual(types, ['meta', 'user', 'tool', 'meta', 'host', 'host', 'assistant'], drv)
            finally:
                b.close()

    def test_retry_api_error_handoff_all_drivers(self):
        for drv in ('claude', 'codex', 'agy'):
            b = Box()
            try:
                r = b.run('--driver', drv, stdin='ERRONCE do task\n')
                self.assertEqual(r.returncode, 0, f'{drv}: {r.stderr}')
                self.assertIn('retrying in 1s (attempt 1, handoff', r.stderr)
                self.assertEqual(r.stdout.strip(), 'Hello from ' + drv)
                sts = b.starts()
                self.assertEqual(len(sts), 2, drv)
                p2 = b.prompts(sts[1]['pid'])[0]
                self.assertIn('New context window for session', p2)
                self.assertIn('Previous attempt failed.', p2)
                types = [x['t'] for x in b.records()]
                self.assertEqual(types, ['meta', 'user', 'meta', 'host', 'host', 'assistant'], drv)
            finally:
                b.close()

    def test_retry_backoff_and_ctrl_c_aborts(self):
        # Infinite retry backs off (1s, then 2s) and Ctrl-C immediately stops during backoff
        b = Box()
        try:
            p = b.popen()
            p.stdin.write('CRASH\n'); p.stdin.flush()
            b.wait_ev(n=2, ev='crash')
            time.sleep(0.25)
            p.send_signal(signal.SIGINT)
            _, err = p.communicate(timeout=5)
            assert_clean(err)
            self.assertEqual(p.returncode, 0, err)
            self.assertIn('retrying in 1s (attempt 1', err)
            self.assertIn('retrying in 2s (attempt 2', err)
            self.assertIn('retry cancelled', err)
            self.assertEqual(len(b.starts()), 2)
        finally:
            b.close()
        # Progress (tool call) resets retry count & backoff back to 1s (attempt 1)
        b2 = Box()
        try:
            r = b2.run(stdin='PROGCRASH\n')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(len(b2.starts()), 4)
            retries = [l for l in r.stderr.splitlines() if 'retrying in ' in l]
            self.assertEqual(len(retries), 3, retries)
            self.assertIn('retrying in 1s (attempt 1', retries[0])
            self.assertIn('retrying in 2s (attempt 2', retries[1])
            self.assertIn('retrying in 1s (attempt 1', retries[2])
        finally:
            b2.close()

    def test_lone_surrogate_and_blank_line(self):
        r = self.b.run(stdin='SURROGATE\n')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), 'hi')
        tools = [x for x in self.b.records() if x['t'] == 'tool']
        self.assertEqual(len(tools), 1)
        self.assertEqual(tools[0]['out'], 'cut \ufffd ok')
        # Whitespace-only input in REPL must not start a turn
        b2 = Box()
        try:
            r2 = b2.run(stdin='   \t  \n/quit\n')
            self.assertEqual(r2.returncode, 0, r2.stderr)
            self.assertEqual(len(b2.starts()), 0)
        finally:
            b2.close()

    def test_audit2_steering_races_all_drivers(self):
        import pty, select
        def run_pty(drv, first_msg, steer_msg, wait_for):
            b = Box()
            master, slave = pty.openpty()
            env = dict(b.env, TERM='xterm-256color', LANG='C.UTF-8')
            proc = subprocess.Popen([MINAR, '--driver', drv], stdin=slave, stdout=slave, stderr=slave, env=env, cwd=b.cwd, close_fds=True)
            os.close(slave)
            buf = bytearray()
            def drain(needle=None, timeout=5.0):
                end = time.time() + timeout
                while time.time() < end:
                    r, _, _ = select.select([master], [], [], 0.05)
                    if r:
                        try:
                            c = os.read(master, 4096)
                            if not c: break
                            buf.extend(c)
                        except OSError:
                            break
                    if needle and needle in buf: return True
                return needle is None or needle in buf
            try:
                self.assertTrue(drain(('[' + drv + ']').encode()))
                time.sleep(0.1); drain(timeout=0.05)
                os.write(master, (first_msg + '\r').encode())
                b.wait_ev(ev='waiting', pump=lambda: drain(timeout=0.02))
                os.write(master, (steer_msg + '\r').encode())
                self.assertTrue(drain(wait_for), buf.decode('utf-8', 'replace'))
                time.sleep(0.15)
                os.write(master, b'/quit\r')
                drain(timeout=3.0)
                proc.wait(timeout=10)
            finally:
                os.close(master)
                if proc.poll() is None: proc.kill(); proc.wait()
            out = buf.decode('utf-8', 'replace')
            assert_clean(out)
            self.assertEqual(proc.returncode, 0, f'{drv}: {out}')
            return b, out

        # 1. claude P1-2: result reports old uuid -> minar waits for steered turn's result
        b1, _ = run_pty('claude', 'STEERRACE q1', 'late steer', b'after-steer')
        try:
            asst = [x['text'] for x in b1.records() if x['t'] == 'assistant']
            self.assertEqual(asst, ['working\nafter-steer'])
            users = [e['msg'] for e in b1.events(ev='recv') if e['msg'].get('type') == 'user']
            self.assertTrue(all(m.get('uuid', '').startswith('minar-') for m in users))
        finally:
            b1.close()

        # 2. codex P2-1: turn/steer refused after turn/completed -> falls back to turn/start
        b2, _ = run_pty('codex', 'STEERREFUSE q1', 'followup', b'recovered:followup')
        try:
            asst = [x['text'] for x in b2.records() if x['t'] == 'assistant']
            self.assertEqual(asst, ['first\nrecovered:followup'])
        finally:
            b2.close()

        # 3. agy/acp steer RPC error preserves old turn AND recovers the refused steer as next prompt (no lost steer)
        b3, _ = run_pty('agy', 'STEERERR q1', 'try steer', b'Hello from agy')
        try:
            self.assertEqual(len(b3.starts()), 1)
            asst = [x['text'] for x in b3.records() if x['t'] == 'assistant']
            self.assertEqual(asst, ['part1\npart2\nHello from agy'])
            self.assertIn('try steer', b3.prompts()[-1])
        finally:
            b3.close()

    def test_turn_end_contract_nudge_and_cap(self):
        # 1. Premature stop with tool progress keeps nudging (resetting nudge count) until [done]
        b1 = Box()
        try:
            r = b1.run(stdin='NUDGE_PROGRESS\n')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('all 3 steps complete', r.stdout)
            self.assertEqual(len(b1.prompts()), 3)
            nudges = [l for l in r.stderr.splitlines() if 'nudging (' in l]
            self.assertEqual(len(nudges), 2, nudges)
            self.assertTrue(all('(1/2)' in l for l in nudges), nudges)
        finally:
            b1.close()

        # 2. need_human returns control to REPL so the next input answers it in the same window
        b2 = Box()
        try:
            r = b2.run(stdin='NEED_HUMAN\n8080\n')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('need_human: choose port', r.stderr)
            self.assertIn('Bound port 8080.', r.stdout)
            self.assertEqual(len(b2.prompts()), 2)
            self.assertEqual(len(b2.starts()), 1)
            users = [x['text'] for x in b2.records() if x['t'] == 'user']
            self.assertEqual(users, ['NEED_HUMAN', '8080'])
        finally:
            b2.close()

        # 3. need_human in --rpc returns status='need_human' immediately with structured event
        b2e = Box()
        try:
            res, frames = b2e.rpc_turn('NEED_HUMAN')
            self.assertEqual((res['status'], res['detail']), ('need_human', 'choose port'))
            self.assertEqual(len(b2e.prompts()), 1)
            nh_evs = [x['params'] for x in frames if x.get('method') == 'event' and x['params'].get('type') == 'need_human']
            self.assertEqual(nh_evs, [{'type': 'need_human', 'text': 'choose port'}])
        finally:
            b2e.close()

        # 4. Stubborn agent with zero tools stops after 2 consecutive nudges (3 total sends, status=incomplete)
        b3 = Box()
        try:
            r = b3.run(stdin='STUBBORN\n')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(len(b3.prompts()), 3)
            self.assertIn('nudging (1/2)', r.stderr)
            self.assertIn('nudging (2/2)', r.stderr)
            self.assertNotIn('\x1b[K', r.stderr)
            res3, _ = b3.rpc_turn('STUBBORN')
            self.assertEqual(res3['status'], 'incomplete')
        finally:
            b3.close()

    def test_host_tool_protocol(self):
        import socket
        # 1. Bidirectional status query + unknown tool rejection + JSON arg + agent-requested handoff
        b = Box()
        try:
            r = b.run(stdin='HOST_EVENTS\nsecond\n/quit\n')
            self.assertEqual(r.returncode, 0, r.stderr)
            # handoff call forced a fresh process for turn 2 even with ctx=100
            self.assertEqual(len(b.starts()), 2)
            evs = [x for x in b.records() if x['t'] == 'host']
            self.assertEqual([(e['tool'], e.get('arg')) for e in evs[:4]], [
                ('handoff', None),
                ('post', '{"raw":true}'),
                ('post', 'line1\nline2'),
                ('done', 'checked'),
            ])
            # Posted replies go to stdout; ordinary assistant text is hidden
            self.assertIn('{"raw":true}\nline1\nline2\n', r.stdout)
            self.assertNotIn('internal monologue only', r.stdout)
            self.assertNotIn('internal monologue only', r.stderr)
        finally:
            b.close()

        # 2. Agent calling need_human and doing unblocked tool work in the SAME turn returns control on turn end
        b2 = Box()
        try:
            r = b2.run(stdin='NH_WITH_WORK\n8080\n')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('need_human: which port?', r.stderr)
            self.assertIn('Bound port 8080.', r.stdout)
            self.assertEqual(len(b2.prompts()), 2)
        finally:
            b2.close()

        # 3. Calling `minar call` outside a host session fails with rc=2
        env = dict(os.environ); env.pop('MINAR_SOCK', None)
        r3 = subprocess.run([MINAR, 'call', 'done'], input='x', capture_output=True, text=True, env=env, timeout=10)
        self.assertEqual(r3.returncode, 2)
        self.assertIn('MINAR_SOCK is not set', r3.stderr)

        # 4. Host socket file is cleaned up after normal exit; unwritable TMPDIR falls back to /tmp (P2-c)
        tmpd = tempfile.mkdtemp(prefix='minar-sock-', dir='/tmp')
        try:
            b4 = Box(TMPDIR=tmpd)
            try:
                r4 = b4.run(stdin='hi\n')
                self.assertEqual(r4.returncode, 0, r4.stderr)
                self.assertEqual(os.listdir(tmpd), [])
            finally:
                b4.close()
        finally:
            os.rmdir(tmpd)
        b4b = Box(TMPDIR='/nonexistent-minar-dir-xyz')
        try:
            r4b = b4b.run(stdin='hi\n')
            self.assertEqual(r4b.returncode, 0, r4b.stderr)
        finally:
            b4b.close()

        # 5. Stale connection queued between turns is drained with "no active turn" (P2-a)
        tmpd5 = tempfile.mkdtemp(prefix='minar-p2a-', dir='/tmp')
        try:
            b5 = Box(TMPDIR=tmpd5)
            try:
                p = b5.popen()
                sp = os.path.join(tmpd5, f'minar-{p.pid}.sock')
                end = time.time() + 5.0
                while not os.path.exists(sp) and time.time() < end:
                    time.sleep(0.02)
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(5.0)
                s.connect(sp)
                s.sendall(b'{"tool":"done","arg":"STALE"}\n')
                p.stdin.write('STUBBORN\n/quit\n'); p.stdin.flush()
                resp = s.recv(4096)
                s.close()
                _, err = p.communicate(timeout=15)
                assert_clean(err)
                self.assertIn(b'no active turn', resp)
                self.assertNotIn('STALE', err)
                self.assertIn('nudging (1/2)', err)
            finally:
                b5.close()
        finally:
            if os.path.exists(tmpd5):
                for f in os.listdir(tmpd5): os.unlink(os.path.join(tmpd5, f))
                os.rmdir(tmpd5)

        # 6. Slow-drip host client is interrupted immediately by SIGINT (P2-b)
        tmpd6 = tempfile.mkdtemp(prefix='minar-p2b-', dir='/tmp')
        try:
            b6 = Box(TMPDIR=tmpd6)
            try:
                p = b6.popen()
                p.stdin.write('SLOW\n'); p.stdin.flush()
                b6.wait_ev(ev='waiting')
                sp = os.path.join(tmpd6, f'minar-{p.pid}.sock')
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(sp)
                s.sendall(b'{')  # incomplete frame, never sends '\n'
                time.sleep(0.15)
                t0 = time.time()
                p.send_signal(signal.SIGINT)
                _, err = p.communicate(timeout=5)
                dt = time.time() - t0
                s.close()
                assert_clean(err)
                self.assertEqual(p.returncode, 0, err)
                self.assertIn('interrupting', err)
                self.assertLess(dt, 1.5, f'SIGINT stalled on slow host client ({dt:.2f}s)')
            finally:
                b6.close()
        finally:
            if os.path.exists(tmpd6):
                for f in os.listdir(tmpd6): os.unlink(os.path.join(tmpd6, f))
                os.rmdir(tmpd6)

    def test_audit3_regressions(self):
        # 1. P1-1: API error with text must NOT reset backoff (must escalate 1s -> 2s)
        b1 = Box()
        try:
            p = b1.popen()
            p.stdin.write('ERRTEXT\n'); p.stdin.flush()
            b1.wait_ev(n=2, ev='start')
            time.sleep(0.35)
            p.send_signal(signal.SIGINT)
            _, err = p.communicate(timeout=5)
            assert_clean(err)
            self.assertEqual(p.returncode, 0, err)
            self.assertIn('retrying in 1s (attempt 1', err)
            self.assertIn('retrying in 2s (attempt 2', err)
            self.assertIn('retry cancelled', err)
        finally:
            b1.close()

        # 2. Proposal A.2: tool-calling loop without host events hits total cap (10 nudges -> incomplete)
        b4 = Box(FAKE_TOOL_NOTAG='1')
        try:
            res4, _ = b4.rpc_turn('TOOL_NO_TAG')
            self.assertEqual(res4['status'], 'incomplete')
            self.assertEqual(len(b4.prompts()), 11)   # 1 initial + 10 nudges total cap
        finally:
            b4.close()

        # 3. P2-4 + P2-5: handoff before nudge preserves original task; piped stderr has no ANSI clear
        b5 = Box(FAKE_WIN='100')
        try:
            r = b5.run('--handoff-at', '1', stdin='STUBBORN ORIG_TASK_42 CTX=500\n')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertNotIn('\x1b[K', r.stderr)
            sts = b5.starts()
            self.assertGreaterEqual(len(sts), 2)
            self.assertIn('ORIG_TASK_42', b5.prompts(sts[1]['pid'])[0])
        finally:
            b5.close()

        # 4. Proposal E: SIGTERM to minar forwards SIGTERM to child process group
        b6 = Box()
        try:
            p = b6.popen()
            p.stdin.write('HANG\n'); p.stdin.flush()
            b6.wait_ev(ev='waiting')
            p.send_signal(signal.SIGTERM)
            p.communicate(timeout=5)
            self.assertEqual(p.returncode, -signal.SIGTERM)
            b6.wait_ev(ev='sigterm', timeout=5)
        finally:
            b6.close()

        # 5. P2-1 + T4: codex steer-B queued while steer-A is in flight is preserved when steer-A is refused
        import pty, select
        b7 = Box()
        master, slave = pty.openpty()
        env = dict(b7.env, TERM='xterm-256color', LANG='C.UTF-8')
        proc = subprocess.Popen([MINAR, '--driver', 'codex'], stdin=slave, stdout=slave, stderr=slave, env=env, cwd=b7.cwd, close_fds=True)
        os.close(slave)
        buf = bytearray()
        def drain(needle=None, timeout=5.0):
            end = time.time() + timeout
            while time.time() < end:
                r, _, _ = select.select([master], [], [], 0.05)
                if r:
                    try:
                        c = os.read(master, 4096)
                        if not c: break
                        buf.extend(c)
                    except OSError:
                        break
                if needle and needle in buf: return True
            return needle is None or needle in buf
        try:
            self.assertTrue(drain(b'[codex]'))
            time.sleep(0.1); drain(timeout=0.05)
            os.write(master, b'STEERQUEUE task\r')
            b7.wait_ev(ev='waiting', pump=lambda: drain(timeout=0.02))
            os.write(master, b'steer-A\r')
            b7.wait_ev(ev='steer_got', pump=lambda: drain(timeout=0.02))
            os.write(master, b'steer-B\r')
            self.assertTrue(drain(b'both:steer-A|steer-B'), buf.decode('utf-8', 'replace'))
            time.sleep(0.15)
            os.write(master, b'/quit\r')
            drain(timeout=3.0)
            proc.wait(timeout=10)
        finally:
            os.close(master)
            if proc.poll() is None: proc.kill(); proc.wait()
            b7.close()
        out = buf.decode('utf-8', 'replace')
        assert_clean(out)
        self.assertEqual(proc.returncode, 0, out)

        # 7. Re-audit P1-new: refused codex turn/steer during active turn must NOT hot-loop (1 steer total, fallback to turn/start)
        b9 = Box()
        master, slave = pty.openpty()
        env = dict(b9.env, TERM='xterm-256color', LANG='C.UTF-8')
        proc = subprocess.Popen([MINAR, '--driver', 'codex'], stdin=slave, stdout=slave, stderr=slave, env=env, cwd=b9.cwd, close_fds=True)
        os.close(slave)
        buf = bytearray()
        def drain9(needle=None, timeout=5.0):
            end = time.time() + timeout
            while time.time() < end:
                r, _, _ = select.select([master], [], [], 0.05)
                if r:
                    try:
                        c = os.read(master, 4096)
                        if not c: break
                        buf.extend(c)
                    except OSError:
                        break
                if needle and needle in buf: return True
            return needle is None or needle in buf
        try:
            self.assertTrue(drain9(b'[codex]'))
            time.sleep(0.1); drain9(timeout=0.05)
            os.write(master, b'STEER_HOTLOOP task\r')
            b9.wait_ev(ev='waiting', pump=lambda: drain9(timeout=0.02))
            os.write(master, b'please-steer\r')
            self.assertTrue(drain9(b'fallback:please-steer'), buf.decode('utf-8', 'replace'))
            time.sleep(0.15)
            os.write(master, b'/quit\r')
            drain9(timeout=3.0)
            proc.wait(timeout=10)
            steers = [e for e in b9.events(ev='recv') if e['msg'].get('method') == 'turn/steer']
            self.assertEqual(len(steers), 1, f'expected 1 turn/steer, got {len(steers)}')
        finally:
            os.close(master)
            if proc.poll() is None: proc.kill(); proc.wait()
            b9.close()
        out = buf.decode('utf-8', 'replace')
        assert_clean(out)
        self.assertEqual(proc.returncode, 0, out)

        # 6. P2-3: blocking write >64KB pipe buffer is interrupted by SIGINT
        b8 = Box(FAKE_BLOCK_STDIN='1')
        try:
            p = b8.popen()
            p.stdin.write('X' * 130000 + '\n')
            p.stdin.flush()
            b8.wait_ev(ev='waiting')
            time.sleep(0.2)
            p.send_signal(signal.SIGINT)
            _, err = p.communicate(timeout=5)
            assert_clean(err)
            self.assertEqual(p.returncode, 0, err)
            self.assertNotIn('retrying in', err)
        finally:
            b8.close()

    def test_session_title(self):
        # 1. Agent sets title (cleaning whitespace, trailing 。/., ESC/BEL), anti-churn rules, manual /title, --resume
        b = Box()
        try:
            long_cjk = '一二三四五六七八九十' * 4  # 40 CJK chars -> truncated to 30
            inp = (
                'SET_TITLE:  修复\t登录超时。。。  \n'   # turn 1: first title -> "修复 登录超时"
                '/status\n'
                'SET_TITLE:修复 登录超时\n'               # turn 2: same title -> ok no-op
                'SET_TITLE:换个标题\n'                     # turn 3: too soon (3 - 1 = 2 < 5) -> rejected
                'turn4\n'
                'turn5\n'
                f'SET_TITLE:{long_cjk}\n'                 # turn 6: 6 - 1 = 5 >= 5 -> 1st change, 30 CJK chars
                'turn7\nturn8\nturn9\nturn10\n'
                'SET_TITLE:第二改\x1b]0;bad\x07题.\n'      # turn 11: 11 - 6 = 5 -> 2nd change, ESC/BEL stripped
                'turn12\nturn13\nturn14\nturn15\n'
                'SET_TITLE:第三改\n'                       # turn 16: change limit (2) reached -> rejected
                '/handoff\n'
                'after handoff\n'                         # new window header includes title
                '/title 手动标题。\n'                      # manual override
                'SET_TITLE:想覆盖手动\n'                   # rejected: user set this title
                '/status\n'
                '/quit\n'
            )
            r = b.run(stdin=inp)
            assert_clean(r.stderr)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('title 修复 登录超时', r.stderr)
            self.assertIn('too soon to retitle', r.stdout)
            self.assertIn('"title":"' + ('一二三四五六七八九十' * 3) + '"', r.stdout)
            self.assertNotIn('\x1b]0;bad', r.stdout)
            self.assertIn('title change limit reached', r.stdout)
            self.assertIn('user set this title', r.stdout)
            self.assertIn('title 手动标题', r.stderr)
            # Handoff window header carried the current title
            p_ho = [p for p in b.prompts() if 'after handoff' in p][0]
            self.assertIn('New context window for session', p_ho)
            self.assertIn('("第二改 ]0;bad 题")', p_ho)

            # 2. --resume restores manual title & blocks agent overwrite
            sid = b.sessions()[0][:-6]
            r2 = b.run('--resume', sid, stdin='/status\nSET_TITLE:重启后想改\n/quit\n')
            assert_clean(r2.stderr)
            self.assertEqual(r2.returncode, 0, r2.stderr)
            self.assertIn('title 手动标题', r2.stderr)
            self.assertIn('user set this title', r2.stdout)
        finally:
            b.close()

    def test_resume_list(self):
        # `minar --resume` with no ID lists saved sessions newest-first as JSONL
        b = Box()
        try:
            r0 = b.run('--resume')
            self.assertEqual(r0.returncode, 0, r0.stderr)
            self.assertEqual(r0.stdout, '')
            # Also exercise empty existing sessions/ dir (must not trigger qsort(NULL, 0) UB)
            os.makedirs(os.path.join(b.minar, 'sessions'), exist_ok=True)
            r0b = b.run('--resume')
            self.assertEqual(r0b.returncode, 0, r0b.stderr)
            self.assertEqual(r0b.stdout, '')

            r1 = b.run(stdin='SET_TITLE:老会话标题\n/quit\n')
            self.assertEqual(r1.returncode, 0, r1.stderr)
            s1 = b.sessions()[0][:-6]
            time.sleep(1.1)  # ensure distinct mtime (1s resolution)
            r2 = b.run(stdin='第二个无标题任务\n')
            self.assertEqual(r2.returncode, 0, r2.stderr)
            sids = [s[:-6] for s in b.sessions()]
            self.assertEqual(len(sids), 2)
            s2 = [s for s in sids if s != s1][0]

            r3 = b.run('--resume')
            assert_clean(r3.stderr)
            self.assertEqual(r3.returncode, 0, r3.stderr)
            rows = [json.loads(l) for l in r3.stdout.splitlines()]
            self.assertEqual([(x['session'], x['title'], x['cwd']) for x in rows], [
                (s2, '第二个无标题任务', b.cwd),
                (s1, '老会话标题', b.cwd),
            ], rows)
            self.assertTrue(all(isinstance(x['updated_at'], int) and x['updated_at'] > 0 for x in rows), rows)
            self.assertGreaterEqual(rows[0]['updated_at'], rows[1]['updated_at'])

            # `minar --resume <id>` in REPL replays transcript history to stderr; `--rpc` stays quiet on stderr
            res4, _ = b.rpc_turn('continue old', '--resume', s1)
            self.assertEqual(res4['status'], 'done')
            p_cont = [p for p in b.prompts() if 'continue old' in p][0]
            self.assertIn(f'New context window for session {s1} ("老会话标题")', p_cont)

            r5 = b.run('--resume', s1, stdin='/quit\n')
            assert_clean(r5.stderr)
            self.assertEqual(r5.returncode, 0, r5.stderr)
            self.assertIn('> SET_TITLE:老会话标题', r5.stderr)
            self.assertIn('[minar] title: 老会话标题', r5.stderr)
            self.assertIn('> continue old', r5.stderr)
            self.assertIn('Hello from claude', r5.stderr)
            self.assertIn(f'session {s1} — 老会话标题', r5.stderr)
            self.assertEqual(r5.stdout, '')
        finally:
            b.close()

    def test_mid_turn_handoff_all_drivers(self):
        # 1. All 3 drivers rotate mid-turn cleanly when ctx hits limit, with 0 backoff and full continuation
        for drv in ('claude', 'codex', 'agy'):
            b = Box()
            try:
                r = b.run('--driver', drv, stdin='MID_HO CTX=750000 long task\n')
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, f'{drv}: {r.stderr}')
                self.assertIn('mid-turn; rotating window', r.stderr, drv)
                self.assertNotIn('retrying in', r.stderr, drv)
                sts = b.starts()
                self.assertEqual(len(sts), 2, drv)
                p2 = b.prompts(sts[1]['pid'])[0]
                self.assertIn('New context window for session', p2, drv)
                self.assertIn('Context window reached limit mid-turn', p2, drv)
                self.assertIn('MID_HO CTX=750000 long task', p2, drv)
                self.assertIn('Hello from ' + drv, r.stdout, drv)
            finally:
                b.close()

        # 1b. P2-2: need_human emitted before mid-turn rotation is preserved into the rotated window
        b_nh = Box()
        try:
            res_nh, frames_nh = b_nh.rpc_turn('MID_HO_NH CTX=750000 task')
            self.assertEqual(res_nh['status'], 'need_human')
            notes = [x['params']['text'] for x in frames_nh if x.get('method') == 'event' and x['params'].get('type') == 'note']
            self.assertTrue(any('mid-turn; rotating window' in n for n in notes), notes)
        finally:
            b_nh.close()

        # 2. P2-1: stale host call arriving during codex handshake is rejected with "no active turn"
        import socket
        tmpd = tempfile.mkdtemp(prefix='minar-hs-', dir='/tmp')
        try:
            b = Box(TMPDIR=tmpd, FAKE_HS_DELAY='1')
            try:
                p = b.popen('--driver', 'codex', '--rpc')
                p.stdin.write(json.dumps({'jsonrpc': '2.0', 'id': 1, 'method': 'turn', 'params': {'text': 'STUBBORN'}}) + '\n')
                p.stdin.flush()
                b.wait_ev(ev='hs_wait')
                sp = os.path.join(tmpd, f'minar-{p.pid}.sock')
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(5.0)
                s.connect(sp)
                s.sendall(b'{"tool":"done","arg":"STALE-HS"}\n')
                resp = s.recv(4096)
                s.close()
                out, err = p.communicate(timeout=15)
                assert_clean(err)
                self.assertIn(b'no active turn', resp)
                res_hs = [json.loads(l) for l in out.splitlines() if l.strip() and json.loads(l).get('id') == 1]
                self.assertEqual(res_hs[0]['result']['status'], 'incomplete')
                self.assertNotIn('STALE-HS', out)
            finally:
                b.close()
        finally:
            if os.path.exists(tmpd):
                for f in os.listdir(tmpd): os.unlink(os.path.join(tmpd, f))
                os.rmdir(tmpd)

    def test_session_flock(self):
        # Concurrent --resume on an active session is rejected by flock; succeeds once released;
        # empty REPL quit unlinks 0-byte session file.
        b = Box()
        try:
            r0 = b.run(stdin='/quit\n')
            self.assertEqual(r0.returncode, 0, r0.stderr)
            self.assertEqual(b.sessions(), [])

            r1 = b.run(stdin='first\n')
            self.assertEqual(r1.returncode, 0, r1.stderr)
            sid = b.sessions()[0][:-6]

            # Hold the session open in a running turn; a second --resume must fail immediately
            p = b.popen('--resume', sid)
            p.stdin.write('SLOW\n'); p.stdin.flush()
            try:
                b.wait_ev(ev='waiting')
                r2 = b.run('--resume', sid, stdin='concurrent\n')
                self.assertEqual(r2.returncode, 1, r2.stderr)
                self.assertIn('already locked', r2.stderr)
            finally:
                p.send_signal(signal.SIGINT)
                p.communicate(timeout=10)

            # Once released, --resume succeeds again
            r3 = b.run('--resume', sid, stdin='after unlock\n')
            assert_clean(r3.stderr)
            self.assertEqual(r3.returncode, 0, r3.stderr)
        finally:
            b.close()

    def test_openai_driver(self):
        # Local mock OpenAI-compatible SSE server: tests reasoning_content + reasoning_details round-trip,
        # Bash tool execution + host `minar call done`, HTTP 429 retry, mid-turn handoff, and missing model.
        import http.server, threading
        reqs = []
        mode = {'kind': 'normal', 'n': 0}

        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass
            def do_POST(self):
                ln = int(self.headers.get('Content-Length', '0'))
                body = json.loads(self.rfile.read(ln).decode('utf-8'))
                reqs.append((self.headers.get('Authorization'), body))
                mode['n'] += 1
                n = mode['n']
                if mode['kind'] == 'retry429' and n == 1:
                    self.send_response(429); self.end_headers()
                    self.wfile.write(b'{"error":{"message":"rate limited"}}')
                    return
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.end_headers()
                def send_ev(obj):
                    self.wfile.write(('data: ' + json.dumps(obj) + '\n\n').encode('utf-8'))
                    self.wfile.flush()
                if mode['kind'] == 'bg_steer':
                    if n == 1:
                        send_ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'bg1', 'type': 'function',
                                 'function': {'name': 'Bash', 'arguments': json.dumps({'command': 'echo started && sleep 30'})}}]}}]})
                        send_ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 10}})
                    elif n == 2:
                        cmd = f'printf "%s" "pivoted ok" | "{MINAR}" call post && printf "%s" "ok" | "{MINAR}" call done'
                        send_ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'bg2', 'type': 'function',
                                 'function': {'name': 'Bash', 'arguments': json.dumps({'command': cmd})}}]}}]})
                        send_ev({'choices': [], 'usage': {'prompt_tokens': 200, 'completion_tokens': 10}})
                    else:
                        send_ev({'choices': [{'delta': {'content': 'done'}}]})
                        send_ev({'choices': [], 'usage': {'prompt_tokens': 250, 'completion_tokens': 5}})
                elif mode['kind'] == 'mid_ho':
                    if n == 1:
                        send_ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'c1', 'type': 'function',
                                 'function': {'name': 'Bash', 'arguments': '{"command":"echo step1"}'}}]}}]})
                        send_ev({'choices': [], 'usage': {'prompt_tokens': 800000, 'completion_tokens': 10}})
                    elif n == 2:
                        cmd = f'printf "%s" "done after rotate" | "{MINAR}" call post && printf "%s" "rotated" | "{MINAR}" call done'
                        send_ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'c2', 'type': 'function',
                                 'function': {'name': 'Bash', 'arguments': json.dumps({'command': cmd})}}]}}]})
                        send_ev({'choices': [], 'usage': {'prompt_tokens': 200, 'completion_tokens': 10}})
                    else:
                        send_ev({'choices': [{'delta': {'content': 'internal after rotate'}}]})
                        send_ev({'choices': [], 'usage': {'prompt_tokens': 250, 'completion_tokens': 5}})
                elif mode['kind'] == 'normal' and n == 1:
                    send_ev({'choices': [{'delta': {'reasoning_content': 'think ', 'reasoning_details': [{'type': 'reasoning.text', 'text': 'think ', 'index': 0}]}}]})
                    send_ev({'choices': [{'delta': {'reasoning_content': 'more', 'reasoning_details': [{'type': 'reasoning.text', 'text': 'more', 'index': 0}]}}]})
                    cmd = f'echo oa-ok && printf "%s" "Hello from openai" | "{MINAR}" call post && printf "%s" "verified" | "{MINAR}" call done'
                    arg = json.dumps({'command': cmd})
                    send_ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'tc_1', 'type': 'function', 'function': {'name': 'Bash', 'arguments': arg[:10]}}]}}]})
                    send_ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'function': {'arguments': arg[10:]}}]}}]})
                    send_ev({'choices': [], 'usage': {'prompt_tokens': 300, 'completion_tokens': 20, 'prompt_tokens_details': {'cached_tokens': 50}}})
                else:
                    if mode['kind'] == 'retry429':
                        cmd = f'printf "%s" "Hello after 429" | "{MINAR}" call post && printf "%s" "after429" | "{MINAR}" call done'
                        if n == 2:
                            send_ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'tc_r', 'type': 'function', 'function': {'name': 'Bash', 'arguments': json.dumps({'command': cmd})}}]}}]})
                            send_ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                            self.wfile.write(b'data: [DONE]\n\n'); return
                    send_ev({'choices': [{'delta': {'content': 'internal '}}]})
                    send_ev({'choices': [{'delta': {'content': 'scratchpad'}}]})
                    send_ev({'choices': [], 'usage': {'prompt_tokens': 400, 'completion_tokens': 15, 'prompt_tokens_details': {'cached_tokens': 100}}})
                self.wfile.write(b'data: [DONE]\n\n')

        srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
        th = threading.Thread(target=srv.serve_forever, daemon=True)
        th.start()
        base = f'http://127.0.0.1:{srv.server_address[1]}/v1'
        try:
            # 1. Normal SSE + reasoning + Bash + minar call done + reasoning_content/details echoed back
            b = Box(OPENAI_BASE_URL=base, OPENAI_API_KEY='sk-test-123', OPENAI_REASONING_EFFORT='medium')
            try:
                r = b.run('--driver', 'openai', '--model', 'test-r1', stdin='do task\n')
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout.strip(), 'Hello from openai')
                self.assertIn('think more', r.stderr)
                self.assertNotIn('internal scratchpad', r.stdout)
                self.assertNotIn('internal scratchpad', r.stderr)
                # Tool header appears before host side-effect note
                self.assertLess(r.stderr.index('Bash: echo oa-ok'), r.stderr.index('[minar] done: verified'))
                self.assertEqual(len(reqs), 2)
                self.assertEqual(reqs[0][0], 'Bearer sk-test-123')
                self.assertEqual(reqs[0][1]['reasoning_effort'], 'medium')
                # [minar] instructions sent in system role, user message kept pure
                self.assertEqual(reqs[0][1]['messages'][0]['role'], 'system')
                self.assertIn('[minar] Session ', reqs[0][1]['messages'][0]['content'])
                self.assertEqual(reqs[0][1]['messages'][1], {'role': 'user', 'content': 'do task'})
                # Verify assistant message in req #2 preserved reasoning_content & merged reasoning_details
                asst = [m for m in reqs[1][1]['messages'] if m['role'] == 'assistant'][0]
                self.assertEqual(asst['reasoning_content'], 'think more')
                self.assertEqual(asst['reasoning_details'], [{'type': 'reasoning.text', 'text': 'think more', 'index': 0}])
                tool_m = [m for m in reqs[1][1]['messages'] if m['role'] == 'tool'][0]
                self.assertIn('oa-ok', tool_m['content'])
            finally:
                b.close()

            # 2. HTTP 429 triggers backoff retry + handoff
            reqs.clear(); mode.update(kind='retry429', n=0)
            b2 = Box(OPENAI_BASE_URL=base)
            try:
                r2 = b2.run('--driver', 'openai', '--model', 'test-r1', stdin='retry task\n')
                assert_clean(r2.stderr)
                self.assertEqual(r2.returncode, 0, r2.stderr)
                self.assertIn('HTTP 429', r2.stderr)
                self.assertIn('retrying in 1s', r2.stderr)
                self.assertIsNone(reqs[0][0])  # no API key -> no Authorization header
            finally:
                b2.close()

            # 3. Mid-turn handoff resets oa_msgs cleanly and continues in fresh window
            reqs.clear(); mode.update(kind='mid_ho', n=0)
            b3 = Box(OPENAI_BASE_URL=base)
            try:
                r3 = b3.run('--driver', 'openai', '--model', 'test-r1', stdin='long openai task\n')
                assert_clean(r3.stderr)
                self.assertEqual(r3.returncode, 0, r3.stderr)
                self.assertIn('mid-turn; rotating window', r3.stderr)
                self.assertEqual(len(reqs), 3)
                # Request 2 is a fresh window (system header with New context window + user handoff msg)
                self.assertEqual(len(reqs[1][1]['messages']), 2)
                self.assertEqual(reqs[1][1]['messages'][0]['role'], 'system')
                self.assertIn('New context window for session', reqs[1][1]['messages'][0]['content'])
                self.assertEqual(reqs[1][1]['messages'][1]['role'], 'user')
            finally:
                b3.close()

            # 4. Missing --model errors immediately without retry
            b4 = Box(OPENAI_BASE_URL=base)
            try:
                res4, frames4 = b4.rpc_turn('hi', '--driver', 'openai')
                self.assertEqual(res4['status'], 'error')
                self.assertTrue(any(x.get('method') == 'event' and 'set --model' in x['params'].get('text', '') for x in frames4), frames4)
            finally:
                b4.close()

            # 5. Mid-turn steer immediately backgrounds a running Bash command (no 30s wait)
            import pty, re, select
            reqs.clear(); mode.update(kind='bg_steer', n=0)
            b5 = Box(OPENAI_BASE_URL=base)
            bg_pid, bg_log = None, None
            try:
                master, slave = pty.openpty()
                env5 = dict(b5.env, TERM='xterm')
                proc = subprocess.Popen([MINAR, '--driver', 'openai', '--model', 'test-r1'],
                                        stdin=slave, stdout=slave, stderr=slave, env=env5, cwd=b5.cwd, close_fds=True)
                os.close(slave)
                buf = bytearray()
                def drain(wait_for=None, timeout=6.0):
                    end = time.time() + timeout
                    while time.time() < end:
                        r, _, _ = select.select([master], [], [], 0.05)
                        if r:
                            try:
                                c = os.read(master, 4096)
                                if not c: break
                                buf.extend(c)
                            except OSError: break
                        if wait_for and wait_for in buf: return True
                    return wait_for is None or wait_for in buf
                try:
                    self.assertTrue(drain(b'[openai]'), buf.decode('utf-8', 'replace'))
                    time.sleep(0.1); drain(timeout=0.05)
                    t0 = time.time()
                    os.write(master, b'run slow\r')
                    self.assertTrue(drain(b'echo started && sleep 30'), buf.decode('utf-8', 'replace'))
                    time.sleep(0.2)
                    os.write(master, b'pivot now\r')
                    self.assertTrue(drain(b'pivoted ok'), buf.decode('utf-8', 'replace'))
                    dt = time.time() - t0
                    self.assertLess(dt, 6.0, f'openai steer blocked instead of backgrounding ({dt:.2f}s)')
                    time.sleep(0.15)
                    os.write(master, b'/quit\r')
                    drain(timeout=3.0)
                    proc.wait(timeout=10)
                finally:
                    os.close(master)
                    if proc.poll() is None: proc.kill(); proc.wait()
                out5 = buf.decode('utf-8', 'replace')
                assert_clean(out5)
                self.assertEqual(proc.returncode, 0, out5)
                self.assertIn('[minar] backgrounded pid ', out5)
                tmsgs = [m['content'] for m in reqs[1][1]['messages'] if m['role'] == 'tool']
                self.assertTrue(tmsgs and '[moved to background on user steer;' in tmsgs[0] and 'started' in tmsgs[0], tmsgs)
                m_bg = re.search(r'pid (\d+), log: ([^ \]]+)', tmsgs[0])
                self.assertIsNotNone(m_bg, tmsgs[0])
                bg_pid, bg_log = int(m_bg.group(1)), m_bg.group(2)
                # Direct SIGTERM to the reported bg_pid must terminate the backgrounded process group
                os.kill(bg_pid, signal.SIGTERM)
                deadline = time.time() + 3.0
                while time.time() < deadline:
                    try: os.kill(bg_pid, 0)
                    except ProcessLookupError: break
                    time.sleep(0.05)
                um = [m['content'] for m in reqs[1][1]['messages'] if m['role'] == 'user']
                self.assertEqual(um[-1], 'pivot now')
            finally:
                if bg_pid:
                    try: os.killpg(bg_pid, signal.SIGKILL)
                    except OSError: pass
                if bg_log and os.path.exists(bg_log):
                    try: os.unlink(bg_log)
                    except OSError: pass
                b5.close()
        finally:
            srv.shutdown(); srv.server_close()

    def test_audit4_fb64806_fixes(self):
        # Regression suite for fb64806 audit: P1-A bg daemon hang, P2-1/P3-3 >2 MiB tail & NUL,
        # P2-2 Ctrl-C parallel tool_calls, P2-3/P2-4 reasoning_details signature, P2-5 call size limit,
        # P2-6/S1 limit() WIN_FALLBACK mid-turn handoff, P2-7 transient 503 same-window retry,
        # P3-1/P3-2/P3-11 tool_calls without index + data: without space + args-only LSan leak,
        # and P3-4 thinking->tool newline separation on codex/agy.
        import http.server, threading
        reqs = []
        mode = {'kind': '', 'n': 0}

        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass
            def do_POST(self):
                ln = int(self.headers.get('Content-Length', '0'))
                body = json.loads(self.rfile.read(ln).decode('utf-8'))
                reqs.append(body)
                mode['n'] += 1
                n = mode['n']
                k = mode['kind']
                if k == 'retry503' and n == 2:
                    self.send_response(503); self.end_headers()
                    self.wfile.write(b'{"error":{"message":"upstream overloaded"}}')
                    return
                if k == 'mid_drop' and n == 2:
                    # Truncated body with Content-Length > sent bytes forces curl non-zero exit after HTTP 200
                    self.send_response(200)
                    self.send_header('Content-Type', 'text/event-stream')
                    self.send_header('Content-Length', '99999')
                    self.end_headers()
                    self.wfile.write(b'data: {"choices":[{"delta":{"content":"half"}}]}\n\n')
                    self.wfile.flush()
                    self.close_connection = True
                    return
                if k == 'steer_503' and n == 1:
                    time.sleep(0.6)
                    self.send_response(503); self.end_headers()
                    self.wfile.write(b'{"error":{"message":"transient 503"}}')
                    return
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.end_headers()
                def ev(obj, sp=True):
                    pfx = 'data: ' if sp else 'data:'
                    self.wfile.write((pfx + json.dumps(obj) + '\n\n').encode('utf-8'))
                    self.wfile.flush()
                done_cmd = f'printf "%s" "ok" | "{MINAR}" call post && printf "%s" "fin" | "{MINAR}" call done'
                if k == 'bg_daemon':
                    if n == 1:
                        cmd = 'sleep 8 >/dev/null 2>&1 & echo bg-started'
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'd1', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': cmd})}}]}}]})
                    elif n == 2:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'd2', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': done_cmd})}}]}}]})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                    ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                elif k == 'big_tail_nul':
                    if n == 1:
                        py = "import sys; sys.stdout.buffer.write(b'HEAD\\x00MID\\n' + b'X'*2300000 + b'\\nFINAL_ERROR_LINE\\n'); sys.exit(3)"
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'b1', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': f'python3 -c "{py}"'})}}]}}]})
                    elif n == 2:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'b2', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': done_cmd})}}]}}]})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                    ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                elif k == 'sig_compat_leak':
                    if n == 1:
                        # P3-2 data: without space + P2-3 signature on 2nd chunk + P3-1 parallel tool_calls without index
                        ev({'choices': [{'delta': {'reasoning_details': [{'type': 'reasoning.text', 'text': 'part1 ', 'index': 0}]}}]}, sp=False)
                        ev({'choices': [{'delta': {'reasoning_details': [{'type': 'reasoning.text', 'text': 'part2', 'signature': 'sig-abc', 'index': 0}]}}]}, sp=False)
                        ev({'choices': [{'delta': {'tool_calls': [
                            {'id': 'p0', 'type': 'function', 'function': {'name': 'Bash', 'arguments': '{"command":"echo p0-out"}'}},
                            {'id': 'p1', 'type': 'function', 'function': {'name': 'Bash', 'arguments': '{"command":"echo p1-out"}'}},
                        ]}}]}, sp=False)
                    elif n == 2:
                        # P3-11 malformed tool_call with arguments only (must not leak under ASan/LSan)
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'function': {'arguments': '{"command":"true"}'}}]}}]})
                    elif n == 3:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'p2', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': done_cmd})}}]}}]})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                    ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                elif k == 'mid_ho_default':
                    if n == 1:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'm1', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': '{"command":"echo s1"}'}}]}}]})
                        ev({'choices': [], 'usage': {'prompt_tokens': 150000, 'completion_tokens': 5}})
                    elif n == 2:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'm2', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': done_cmd})}}]}}]})
                        ev({'choices': [], 'usage': {'prompt_tokens': 200, 'completion_tokens': 5}})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                        ev({'choices': [], 'usage': {'prompt_tokens': 250, 'completion_tokens': 5}})
                elif k == 'retry503':
                    if n == 1:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'r1', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': '{"command":"echo step-before-503"}'}}]}}]})
                    elif n == 3:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'r2', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': done_cmd})}}]}}]})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                    ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                elif k == 'intr_par':
                    if n == 1:
                        ev({'choices': [{'delta': {'tool_calls': [
                            {'index': 0, 'id': 'ip0', 'type': 'function', 'function': {'name': 'Bash', 'arguments': '{"command":"echo intr-ready && sleep 10"}'}},
                            {'index': 1, 'id': 'ip1', 'type': 'function', 'function': {'name': 'Bash', 'arguments': '{"command":"echo never1"}'}},
                            {'index': 2, 'id': 'ip2', 'type': 'function', 'function': {'name': 'Bash', 'arguments': '{"command":"echo never2"}'}},
                        ]}}]})
                    elif n == 2:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'ip3', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': done_cmd})}}]}}]})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                    ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                elif k == 'post_limit':
                    if n == 1:
                        cmd = (
                            f'python3 -c "import sys; sys.stdout.write(\'A\'*300000)" | "{MINAR}" call post; echo rc1=$?; '
                            f'python3 -c "import sys; sys.stdout.write(\'\\"\'*200000)" | "{MINAR}" call post; echo rc2=$?; '
                            f'{done_cmd}'
                        )
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'pl1', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': cmd})}}]}}]})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                    ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                elif k == 'bash_timeout':
                    if n == 1:
                        cmd = f'echo before-timeout; sleep 0.3; "{MINAR}" call status >/dev/null; sleep 20'
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'bt1', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': cmd})}}]}}]})
                    elif n == 2:
                        # N1 regression: kill -HUP <bg_pid> must terminate command AND keep MINAR_SOCK alive
                        t1 = [m['content'] for m in body['messages'] if m['role'] == 'tool'][0]
                        import re as _re
                        bp = _re.search(r'pid (\d+)', t1).group(1)
                        cmd = f'kill -HUP {bp}; sleep 0.2; "{MINAR}" call status >/dev/null && {done_cmd}'
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'bt2', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': cmd})}}]}}]})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                    ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                elif k == 'mid_drop':
                    if n == 1:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'md1', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': '{"command":"echo before-drop"}'}}]}}]})
                        ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                    elif n == 2:
                        # N3 regression: HTTP 200 with Content-Length mismatch -> curl exits non-0 mid-stream
                        # Handled before send_response(200) below; unreachable here
                        pass
                    elif n == 3:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'md2', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': done_cmd})}}]}}]})
                        ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                        ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                elif k == 'steer_503':
                    if n == 2:
                        ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 's5', 'type': 'function',
                            'function': {'name': 'Bash', 'arguments': json.dumps({'command': done_cmd})}}]}}]})
                    else:
                        ev({'choices': [{'delta': {'content': 'end'}}]})
                    ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                self.wfile.write(b'data: [DONE]\n\n')

        srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        base = f'http://127.0.0.1:{srv.server_address[1]}/v1'
        try:
            # 1. P1-A: background daemon in Bash must not hang
            reqs.clear(); mode.update(kind='bg_daemon', n=0)
            b = Box(OPENAI_BASE_URL=base)
            try:
                t0 = time.time()
                r = b.run('--driver', 'openai', '--model', 'm', stdin='bg\n')
                dt = time.time() - t0
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertLess(dt, 4.0, f'bg daemon hung ({dt:.2f}s)')
                self.assertIn('bg-started', [m['content'] for m in reqs[1]['messages'] if m['role'] == 'tool'][0])
            finally: b.close()

            # 2. P2-1 + P3-3: >2 MiB output with embedded NUL keeps FINAL_ERROR_LINE and [exit 3]
            reqs.clear(); mode.update(kind='big_tail_nul', n=0)
            b = Box(OPENAI_BASE_URL=base)
            try:
                r = b.run('--driver', 'openai', '--model', 'm', stdin='big\n')
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, r.stderr)
                tout = [m['content'] for m in reqs[1]['messages'] if m['role'] == 'tool'][0]
                self.assertIn('HEAD MID', tout)
                self.assertIn('FINAL_ERROR_LINE', tout)
                self.assertIn('[exit 3]', tout)
            finally: b.close()

            # 3. P2-3 + P3-1 + P3-2 + P3-11: signature preserved, data: without space, parallel tool_calls without index, no leak
            reqs.clear(); mode.update(kind='sig_compat_leak', n=0)
            b = Box(OPENAI_BASE_URL=base)
            try:
                r = b.run('--driver', 'openai', '--model', 'm', stdin='compat\n')
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, r.stderr)
                asst = [m for m in reqs[1]['messages'] if m['role'] == 'assistant'][0]
                self.assertEqual(asst['reasoning_details'],
                                 [{'type': 'reasoning.text', 'text': 'part1 part2', 'signature': 'sig-abc', 'index': 0}])
                touts = [m['content'].strip() for m in reqs[1]['messages'] if m['role'] == 'tool']
                self.assertEqual(touts, ['p0-out', 'p1-out'])
                # P3-C: args-only malformed tool_calls without content must set content="" (not null)
                asst2 = [m for m in reqs[2]['messages'] if m['role'] == 'assistant'][1]
                self.assertEqual(asst2['content'], '')
                self.assertNotIn('tool_calls', asst2)
            finally: b.close()

            # 4. P2-6 + S1: default --handoff-at 0.75 triggers mid-turn handoff at 150k on openai
            reqs.clear(); mode.update(kind='mid_ho_default', n=0)
            b = Box(OPENAI_BASE_URL=base)
            try:
                r = b.run('--driver', 'openai', '--model', 'm', stdin='midho\n')
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn('ctx 150000 >= 150000 mid-turn; rotating window', r.stderr)
                self.assertEqual(len(reqs[1]['messages']), 2)
            finally: b.close()

            # 5. P2-7: transient HTTP 503 retries in same window without dropping oa_msgs
            reqs.clear(); mode.update(kind='retry503', n=0)
            b = Box(OPENAI_BASE_URL=base)
            try:
                r = b.run('--driver', 'openai', '--model', 'm', stdin='r503\n')
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn('same window', r.stderr)
                self.assertEqual([m['role'] for m in reqs[2]['messages']], ['system', 'user', 'assistant', 'tool'])
                self.assertIn('step-before-503', reqs[2]['messages'][3]['content'])
            finally: b.close()

            # 6. P2-5: minar call post oversized / escaped-oversized fails with body too large
            reqs.clear(); mode.update(kind='post_limit', n=0)
            b = Box(OPENAI_BASE_URL=base)
            try:
                r = b.run('--driver', 'openai', '--model', 'm', stdin='lim\n')
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, r.stderr)
                tout = [m['content'] for m in reqs[1]['messages'] if m['role'] == 'tool'][0]
                self.assertIn('rc1=1', tout)
                self.assertIn('rc2=1', tout)
                self.assertEqual(tout.count('body too large'), 2, tout)
                self.assertEqual(r.stdout.strip(), 'ok')
            finally: b.close()

            # 7. P2-2: Ctrl-C during parallel tool_calls still records replies for all tool_call_ids
            import pty, select
            reqs.clear(); mode.update(kind='intr_par', n=0)
            b = Box(OPENAI_BASE_URL=base)
            try:
                master, slave = pty.openpty()
                proc = subprocess.Popen([MINAR, '--driver', 'openai', '--model', 'm'],
                                        stdin=slave, stdout=slave, stderr=slave, env=dict(b.env, TERM='xterm'),
                                        cwd=b.cwd, close_fds=True)
                os.close(slave)
                buf = bytearray()
                def drain(wait_for=None, timeout=5.0, since=0):
                    end = time.time() + timeout
                    while time.time() < end:
                        rr, _, _ = select.select([master], [], [], 0.05)
                        if rr:
                            try:
                                c = os.read(master, 4096)
                                if not c: break
                                buf.extend(c)
                            except OSError: break
                        if wait_for and wait_for in buf[since:]: return True
                    return wait_for is None or wait_for in buf[since:]
                try:
                    self.assertTrue(drain(b'[openai]'))
                    time.sleep(0.1); drain(timeout=0.05)
                    os.write(master, b'run par\r')
                    self.assertTrue(drain(b'echo intr-ready'))
                    time.sleep(0.25)
                    p_mark = len(buf)
                    proc.send_signal(signal.SIGINT)
                    self.assertTrue(drain(b'interrupting', since=p_mark), buf.decode('utf-8', 'replace'))
                    self.assertTrue(drain('❯'.encode('utf-8'), since=buf.rfind(b'interrupting')), buf.decode('utf-8', 'replace'))
                    os.write(master, b'continue\r')
                    self.assertTrue(drain(b'done: fin'), buf.decode('utf-8', 'replace'))
                    self.assertTrue(drain('❯'.encode('utf-8'), since=buf.rfind(b'done: fin')), buf.decode('utf-8', 'replace'))
                    os.write(master, b'/quit\r')
                    drain(timeout=3.0)
                    proc.wait(timeout=10)
                finally:
                    os.close(master)
                    if proc.poll() is None: proc.kill(); proc.wait()
                self.assertEqual(proc.returncode, 0, buf.decode('utf-8', 'replace'))
                self.assertEqual([m['role'] for m in reqs[1]['messages']],
                                 ['system', 'user', 'assistant', 'tool', 'tool', 'tool', 'user'])
                self.assertEqual([m['tool_call_id'] for m in reqs[1]['messages'] if m['role'] == 'tool'],
                                 ['ip0', 'ip1', 'ip2'])
            finally: b.close()

            # 8. P3-4: codex/agy thinking followed by tool call starts tool on its own line
            for drv in ('codex', 'agy'):
                b = Box()
                try:
                    r = b.run('--driver', drv, stdin='THINK TOOL\n')
                    assert_clean(r.stderr)
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertNotRegex(r.stderr, r'[^\n][·*] Bash')
                finally: b.close()

            # 9. P2-8: openai Bash timeout auto-backgrounds without killing; host calls don't reset deadline
            import re
            reqs.clear(); mode.update(kind='bash_timeout', n=0)
            b = Box(OPENAI_BASE_URL=base, MINAR_BASH_TIMEOUT='1')
            bg_pid, bg_log = None, None
            try:
                t0 = time.time()
                r = b.run('--driver', 'openai', '--model', 'm', stdin='slow\n')
                dt = time.time() - t0
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertLess(dt, 4.0, f'bash timeout did not trigger ({dt:.2f}s)')
                self.assertIn('backgrounded pid ', r.stderr)
                self.assertIn('timeout, ', r.stderr)
                tout = [m['content'] for m in reqs[1]['messages'] if m['role'] == 'tool'][0]
                self.assertIn('[moved to background after 1s timeout;', tout)
                self.assertIn('before-timeout', tout)
                m_bg = re.search(r'pid (\d+), log: ([^ \]]+)', tout)
                self.assertIsNotNone(m_bg, tout)
                self.assertIn('kill -- -', tout)
                bg_pid, bg_log = int(m_bg.group(1)), m_bg.group(2)
                # N1 verified: kill -HUP inside req #2 already terminated bg_pid without removing MINAR_SOCK
                end_t = time.time() + 3.0
                while time.time() < end_t:
                    try: os.kill(bg_pid, 0)
                    except ProcessLookupError: break
                    time.sleep(0.05)
            finally:
                if bg_pid:
                    try: os.killpg(bg_pid, signal.SIGKILL)
                    except OSError: pass
                if bg_log and os.path.exists(bg_log):
                    try: os.unlink(bg_log)
                    except OSError: pass
                b.close()

            # 10. N3: mid-stream disconnect (HTTP 200, curl non-zero) retries in same window
            reqs.clear(); mode.update(kind='mid_drop', n=0)
            b = Box(OPENAI_BASE_URL=base)
            try:
                r = b.run('--driver', 'openai', '--model', 'm', stdin='drop\n')
                assert_clean(r.stderr)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn('same window', r.stderr)
                self.assertEqual([m['role'] for m in reqs[2]['messages']], ['system', 'user', 'assistant', 'tool'])
                self.assertIn('before-drop', reqs[2]['messages'][3]['content'])
            finally: b.close()

            # 11. N2: steer queued during a failing 503 request is delivered on same-window resend
            reqs.clear(); mode.update(kind='steer_503', n=0)
            b = Box(OPENAI_BASE_URL=base)
            try:
                master, slave = pty.openpty()
                proc = subprocess.Popen([MINAR, '--driver', 'openai', '--model', 'm'],
                                        stdin=slave, stdout=slave, stderr=slave, env=dict(b.env, TERM='xterm'),
                                        cwd=b.cwd, close_fds=True)
                os.close(slave)
                buf = bytearray()
                def drain2(wait_for=None, timeout=6.0, since=0):
                    end = time.time() + timeout
                    while time.time() < end:
                        rr, _, _ = select.select([master], [], [], 0.05)
                        if rr:
                            try:
                                c = os.read(master, 4096)
                                if not c: break
                                buf.extend(c)
                            except OSError: break
                        if wait_for and wait_for in buf[since:]: return True
                    return wait_for is None or wait_for in buf[since:]
                try:
                    self.assertTrue(drain2(b'[openai]'))
                    time.sleep(0.1); drain2(timeout=0.05)
                    os.write(master, b'initial\r')
                    time.sleep(0.15)
                    os.write(master, b'keep-this-steer\r')
                    self.assertTrue(drain2(b'done: fin'), buf.decode('utf-8', 'replace'))
                    self.assertTrue(drain2('❯'.encode('utf-8'), since=buf.rfind(b'done: fin')), buf.decode('utf-8', 'replace'))
                    os.write(master, b'/quit\r')
                    drain2(timeout=3.0)
                    proc.wait(timeout=10)
                finally:
                    os.close(master)
                    if proc.poll() is None: proc.kill(); proc.wait()
                self.assertEqual(proc.returncode, 0, buf.decode('utf-8', 'replace'))
                um = [m['content'] for m in reqs[1]['messages'] if m['role'] == 'user']
                self.assertIn('keep-this-steer', um, reqs[1]['messages'])
            finally: b.close()
        finally:
            srv.shutdown(); srv.server_close()

    def test_rpc_stdio_protocol(self):
        # End-to-end JSON-RPC 2.0 over stdio (--rpc): ready/events, error codes, turn/status/title/handoff/switch,
        # mid-turn status/steer/re-entrancy/cancel escalation, backoff cancel, need_human, pipelined+EOF,
        # --resume without replay, and openai steer-to-background.
        import http.server, re, select, threading

        def start_rpc(box, *args):
            p = subprocess.Popen(
                [MINAR, '--rpc', *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, bufsize=0, env=box.env, cwd=box.cwd
            )
            p._rbuf = bytearray()
            return p

        def send(proc, obj):
            data = ((obj if isinstance(obj, str) else json.dumps(obj)) + '\n').encode('utf-8')
            proc.stdin.write(data)
            proc.stdin.flush()

        def recv_until(proc, pred, timeout=10.0):
            msgs = []
            end = time.time() + timeout
            fd = proc.stdout.fileno()
            while time.time() < end:
                while b'\n' in proc._rbuf:
                    nl = proc._rbuf.index(b'\n')
                    line = bytes(proc._rbuf[:nl]).decode('utf-8')
                    del proc._rbuf[:nl + 1]
                    m = json.loads(line)
                    msgs.append(m)
                    if pred(m): return msgs
                r, _, _ = select.select([fd], [], [], 0.05)
                if r:
                    chunk = os.read(fd, 4096)
                    if not chunk: break
                    proc._rbuf.extend(chunk)
            raise AssertionError(f'timeout waiting for RPC frame; got {msgs!r}')

        # 0. Removed -p flag and conflicting CLI flags rejected with exit 2
        b0 = Box()
        try:
            for bad in (('-p', 'hi'), ('--rpc', '-p', 'hi'), ('--rpc', '--resume')):
                r = subprocess.run([MINAR, *bad], capture_output=True, text=True, env=b0.env, cwd=b0.cwd, timeout=5)
                self.assertEqual(r.returncode, 2, (bad, r.stderr))
        finally: b0.close()

        # 1. Persistent session: ready, error codes, turn+events, title, handoff, switch, mid-turn steer/status/cancel, need_human
        b = Box()
        try:
            p = start_rpc(b)
            try:
                # ready notification on startup
                init = recv_until(p, lambda m: m.get('method') == 'event' and m['params'].get('type') == 'ready')
                rdy = init[-1]['params']
                sid = rdy['session']
                self.assertEqual(rdy['driver'], 'claude')
                self.assertEqual(rdy['cwd'], b.cwd)
                self.assertFalse(rdy['in_turn'])

                # JSON-RPC 2.0 error handling: parse error (-32700) vs valid non-object/batch (-32600) + silent notification
                send(p, '{bad json')
                m = recv_until(p, lambda x: 'error' in x)[-1]
                self.assertEqual((m['id'], m['error']['code']), (None, -32700))

                for bad_json in ('1', '"x"', 'null', '[]', '[{"jsonrpc":"2.0","id":1,"method":"status"}]'):
                    send(p, bad_json)
                    m = recv_until(p, lambda x: 'error' in x)[-1]
                    self.assertEqual((m['id'], m['error']['code']), (None, -32600), bad_json)

                send(p, {'jsonrpc': '2.0', 'id': True, 'method': 'status'})
                m = recv_until(p, lambda x: 'error' in x)[-1]
                self.assertEqual((m['id'], m['error']['code']), (None, -32600))

                send(p, {'jsonrpc': '2.0', 'method': 'unknown_notif'})  # no id -> no reply
                send(p, {'jsonrpc': '2.0', 'id': 'e1', 'method': 'nope'})
                m = recv_until(p, lambda x: x.get('id') == 'e1')[-1]
                self.assertEqual(m['error']['code'], -32601)

                send(p, {'jsonrpc': '2.0', 'id': 'e2', 'method': 'turn', 'params': []})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 'e2')[-1]['error']['code'], -32602)

                send(p, {'jsonrpc': '2.0', 'id': 'e2t', 'method': 'title'})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 'e2t')[-1]['error']['code'], -32602)

                send(p, {'jsonrpc': '2.0', 'id': 'e2t2', 'method': 'title', 'params': {'text': 123}})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 'e2t2')[-1]['error']['code'], -32602)

                send(p, {'jsonrpc': '2.0', 'id': 'e2m', 'method': 'switch', 'params': {'driver': 'claude', 'model': 123}})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 'e2m')[-1]['error']['code'], -32602)

                send(p, {'jsonrpc': '2.0', 'id': 'e3', 'method': 'steer', 'params': {'text': 'x'}})
                m = recv_until(p, lambda x: x.get('id') == 'e3')[-1]
                self.assertEqual((m['error']['code'], m['error']['message']), (-32002, 'no active turn'))

                send(p, {'jsonrpc': '2.0', 'id': 'e4', 'method': 'cancel'})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 'e4')[-1]['error']['code'], -32002)

                # Full turn with thinking + tool + post + structured done event (no exit_code)
                send(p, {'jsonrpc': '2.0', 'id': 1, 'method': 'turn', 'params': {'text': 'THINK PAR'}})
                frames = recv_until(p, lambda x: x.get('id') == 1)
                ev_types = [x['params']['type'] for x in frames if x.get('method') == 'event']
                for et in ('think', 'tool_start', 'tool_end', 'post', 'done'):
                    self.assertIn(et, ev_types, ev_types)
                res1 = frames[-1]['result']
                self.assertEqual((res1['status'], res1['detail']), ('done', 'ok'))
                self.assertNotIn('exit_code', res1)
                self.assertIn('ctx', res1); self.assertIn('tokens', res1)
                posts = [x['params']['text'] for x in frames if x.get('method') == 'event' and x['params']['type'] == 'post']
                self.assertIn('Hello from claude', posts)
                dones = [x['params'] for x in frames if x.get('method') == 'event' and x['params']['type'] == 'done']
                self.assertEqual(dones, [{'type': 'done', 'text': 'ok'}])

                # Manual title + handoff + switch
                send(p, {'jsonrpc': '2.0', 'id': 2, 'method': 'title', 'params': {'text': '远程任务。'}})
                tf = recv_until(p, lambda x: x.get('id') == 2)
                self.assertEqual(tf[-1]['result'], {'ok': True, 'title': '远程任务'})
                self.assertTrue(any(x.get('method') == 'event' and x['params'].get('type') == 'title'
                                    and x['params']['manual'] for x in tf))

                send(p, {'jsonrpc': '2.0', 'id': 3, 'method': 'handoff'})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 3)[-1]['result'], {'ok': True})

                send(p, {'jsonrpc': '2.0', 'id': 4, 'method': 'switch', 'params': {'driver': 'codex', 'model': 'm-rpc'}})
                sw = recv_until(p, lambda x: x.get('id') == 4)[-1]['result']
                self.assertEqual(sw, {'ok': True, 'driver': 'codex', 'model': 'm-rpc'})

                # Mid-turn status, re-entrant turn rejection (-32001), and steer with leading '/'
                send(p, {'jsonrpc': '2.0', 'id': 5, 'method': 'turn', 'params': {'text': 'SLOW'}})
                b.wait_ev(ev='waiting')
                send(p, {'jsonrpc': '2.0', 'id': 6, 'method': 'status'})
                st6 = recv_until(p, lambda x: x.get('id') == 6)[-1]['result']
                self.assertTrue(st6['in_turn'])
                self.assertEqual((st6['driver'], st6['model'], st6['title']), ('codex', 'm-rpc', '远程任务'))

                send(p, {'jsonrpc': '2.0', 'id': 7, 'method': 'turn', 'params': {'text': 'nested'}})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 7)[-1]['error']['code'], -32001)

                send(p, {'jsonrpc': '2.0', 'id': 8, 'method': 'steer', 'params': {'text': '/tmp/check-this'}})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 8)[-1]['result'], {'ok': True})
                t5 = recv_until(p, lambda x: x.get('id') == 5)[-1]['result']
                self.assertEqual(t5['status'], 'done')
                steers = [e['msg']['params']['input'][0]['text'] for e in b.events(ev='recv') if e['msg'].get('method') == 'turn/steer']
                self.assertIn('/tmp/check-this', steers, steers)

                # Mid-turn cancel escalation (1st protocol cancel ignored -> 2nd SIGTERM kills; no REPL Ctrl-C wording)
                send(p, {'jsonrpc': '2.0', 'id': 9, 'method': 'turn', 'params': {'text': 'HANG'}})
                b.wait_ev(2, ev='waiting')
                send(p, {'jsonrpc': '2.0', 'id': 10, 'method': 'cancel'})
                c10 = recv_until(p, lambda x: x.get('id') == 10)
                self.assertEqual(c10[-1]['result'], {'ok': True})
                self.assertFalse(any('Ctrl-C' in x.get('params', {}).get('text', '') for x in c10), c10)
                time.sleep(0.2)
                send(p, {'jsonrpc': '2.0', 'id': 11, 'method': 'cancel'})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 11)[-1]['result'], {'ok': True})
                t9 = recv_until(p, lambda x: x.get('id') == 9)[-1]['result']
                self.assertEqual(t9['status'], 'cancelled')

                # need_human returns immediately with structured event (no REPL wording)
                send(p, {'jsonrpc': '2.0', 'id': 12, 'method': 'switch', 'params': {'driver': 'claude'}})
                recv_until(p, lambda x: x.get('id') == 12)
                send(p, {'jsonrpc': '2.0', 'id': 13, 'method': 'turn', 'params': {'text': 'NEED_HUMAN'}})
                f13 = recv_until(p, lambda x: x.get('id') == 13)
                t13 = f13[-1]['result']
                self.assertEqual((t13['status'], t13['detail']), ('need_human', 'choose port'))
                self.assertTrue(any(x.get('method') == 'event' and x['params'] == {'type': 'need_human', 'text': 'choose port'} for x in f13), f13)
                self.assertFalse(any('type anytime' in x.get('params', {}).get('text', '') for x in f13), f13)

                # Retry backoff: status, steer (distinct error), cancel mid-backoff (no Ctrl-C wording)
                send(p, {'jsonrpc': '2.0', 'id': 14, 'method': 'turn', 'params': {'text': 'CRASH'}})
                rb = recv_until(p, lambda x: x.get('method') == 'event' and x['params'].get('type') == 'note'
                                           and 'retrying in' in x['params']['text'])
                self.assertNotIn('Ctrl-C', rb[-1]['params']['text'])
                send(p, {'jsonrpc': '2.0', 'id': 15, 'method': 'status'})
                self.assertTrue(recv_until(p, lambda x: x.get('id') == 15)[-1]['result']['in_turn'])
                send(p, {'jsonrpc': '2.0', 'id': '15s', 'method': 'steer', 'params': {'text': 'wait'}})
                ms = recv_until(p, lambda x: x.get('id') == '15s')[-1]
                self.assertEqual((ms['error']['code'], ms['error']['message']), (-32002, 'turn is starting or retrying'))
                send(p, {'jsonrpc': '2.0', 'id': 16, 'method': 'cancel'})
                self.assertEqual(recv_until(p, lambda x: x.get('id') == 16)[-1]['result'], {'ok': True})
                t14 = recv_until(p, lambda x: x.get('id') == 14)[-1]['result']
                self.assertEqual(t14['status'], 'cancelled')

                p.stdin.close()
                p.wait(timeout=10)
                err = p.stderr.read().decode('utf-8', 'replace')
                assert_clean(err)
                self.assertEqual(err, '', f'unexpected stderr in --rpc mode: {err!r}')
                self.assertEqual(p.returncode, 0)
            finally:
                if p.poll() is None: p.kill(); p.wait()
                for s in (p.stdin, p.stdout, p.stderr):
                    try: s.close()
                    except OSError: pass

            # 2. One-shot pipelined stdin + immediate EOF on --resume <sid> --rpc
            piped = (
                json.dumps({'jsonrpc': '2.0', 'id': 'p1', 'method': 'turn', 'params': {'text': 'hi'}}) + '\n' +
                json.dumps({'jsonrpc': '2.0', 'id': 'p2', 'method': 'status'}) + '\n'
            )
            r = subprocess.run([MINAR, '--rpc', '--resume', sid], input=piped,
                               capture_output=True, text=True, env=b.env, cwd=b.cwd, timeout=15)
            assert_clean(r.stderr)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stderr, '')
            lines = [json.loads(l) for l in r.stdout.splitlines() if l.strip()]
            self.assertEqual(lines[0]['params']['type'], 'ready')
            self.assertEqual(lines[0]['params']['title'], '远程任务')
            by_id = {x['id']: x for x in lines if 'id' in x}
            self.assertEqual(by_id['p1']['result']['status'], 'done')
            self.assertEqual(by_id['p2']['result']['session'], sid)
        finally: b.close()

        # 3. OpenAI --rpc mid-turn steer immediately backgrounds slow Bash command
        reqs = []
        state = {'n': 0}
        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass
            def do_POST(self):
                ln = int(self.headers.get('Content-Length', '0'))
                reqs.append(json.loads(self.rfile.read(ln).decode('utf-8')))
                state['n'] += 1
                n = state['n']
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.end_headers()
                def ev(o): self.wfile.write(('data: ' + json.dumps(o) + '\n\n').encode()); self.wfile.flush()
                if n == 1:
                    ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'rb1', 'type': 'function',
                        'function': {'name': 'Bash', 'arguments': json.dumps({'command': 'echo rpc-started && sleep 30'})}}]}}]})
                elif n == 2:
                    cmd = f'printf "%s" "rpc-pivoted" | "{MINAR}" call post && printf "%s" "ok" | "{MINAR}" call done'
                    ev({'choices': [{'delta': {'tool_calls': [{'index': 0, 'id': 'rb2', 'type': 'function',
                        'function': {'name': 'Bash', 'arguments': json.dumps({'command': cmd})}}]}}]})
                else:
                    ev({'choices': [{'delta': {'content': 'end'}}]})
                ev({'choices': [], 'usage': {'prompt_tokens': 100, 'completion_tokens': 5}})
                self.wfile.write(b'data: [DONE]\n\n')
        srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        b3 = Box(OPENAI_BASE_URL=f'http://127.0.0.1:{srv.server_address[1]}/v1')
        bg_pid, bg_log = None, None
        try:
            p = start_rpc(b3, '--driver', 'openai', '--model', 'm')
            try:
                recv_until(p, lambda m: m.get('method') == 'event' and m['params'].get('type') == 'ready')
                t0 = time.time()
                send(p, {'jsonrpc': '2.0', 'id': 'oa1', 'method': 'turn', 'params': {'text': 'go'}})
                recv_until(p, lambda m: m.get('method') == 'event' and m['params'].get('type') == 'tool_start')
                time.sleep(0.2)
                send(p, {'jsonrpc': '2.0', 'id': 'oa2', 'method': 'steer', 'params': {'text': 'pivot rpc'}})
                frames = recv_until(p, lambda m: m.get('id') == 'oa1')
                dt = time.time() - t0
                self.assertLess(dt, 5.0, f'openai --rpc steer did not background ({dt:.2f}s)')
                self.assertEqual(frames[-1]['result']['status'], 'done')
                tends = [x['params']['output'] for x in frames if x.get('method') == 'event' and x['params']['type'] == 'tool_end']
                self.assertTrue(tends and '[moved to background on user steer;' in tends[0], tends)
                m_bg = re.search(r'pid (\d+), log: ([^ \]]+)', tends[0])
                bg_pid, bg_log = int(m_bg.group(1)), m_bg.group(2)
                p.stdin.close(); p.wait(timeout=10)
                err = p.stderr.read().decode('utf-8', 'replace')
                assert_clean(err)
                self.assertEqual(err, '')
            finally:
                if p.poll() is None: p.kill(); p.wait()
                for s in (p.stdin, p.stdout, p.stderr):
                    try: s.close()
                    except OSError: pass
        finally:
            if bg_pid:
                try: os.killpg(bg_pid, signal.SIGKILL)
                except OSError: pass
            if bg_log and os.path.exists(bg_log):
                try: os.unlink(bg_log)
                except OSError: pass
            b3.close(); srv.shutdown(); srv.server_close()

        # 4. Abrupt remote peer drop (both stdin & stdout closed mid-turn, e.g. ssh -T disconnect):
        # minar must detect broken stdout, terminate the child, exit cleanly, and release session flock.
        b4 = Box()
        try:
            p4 = start_rpc(b4)
            try:
                sid4 = recv_until(p4, lambda m: m.get('method') == 'event' and m['params'].get('type') == 'ready')[-1]['params']['session']
                send(p4, {'jsonrpc': '2.0', 'id': 1, 'method': 'turn', 'params': {'text': 'HANG'}})
                b4.wait_ev(ev='waiting')
                t0 = time.time()
                p4.stdin.close(); p4.stdout.close()
                p4.wait(timeout=6)
                dt = time.time() - t0
                self.assertLess(dt, 5.0, f'abrupt peer drop did not exit promptly ({dt:.2f}s)')
                err4 = p4.stderr.read().decode('utf-8', 'replace')
                assert_clean(err4)
                # Session flock is immediately available for --resume
                r4 = subprocess.run([MINAR, '--rpc', '--resume', sid4], input='',
                                    capture_output=True, text=True, env=b4.env, cwd=b4.cwd, timeout=5)
                self.assertEqual(r4.returncode, 0, r4.stderr)
                self.assertEqual(json.loads(r4.stdout.splitlines()[0])['params']['session'], sid4)
            finally:
                if p4.poll() is None: p4.kill(); p4.wait()
                for s in (p4.stdin, p4.stdout, p4.stderr):
                    try: s.close()
                    except OSError: pass
        finally: b4.close()

        # 5. P1-1: Hung driver handshake (codex & agy) responds to status/cancel and exits on abrupt peer drop
        for drv in ('codex', 'agy'):
            b5 = Box(FAKE_HS_HANG='1')
            try:
                p5 = start_rpc(b5, '--driver', drv)
                try:
                    recv_until(p5, lambda m: m.get('method') == 'event' and m['params'].get('type') == 'ready')
                    send(p5, {'jsonrpc': '2.0', 'id': 1, 'method': 'turn', 'params': {'text': 'hi'}})
                    b5.wait_ev(ev='waiting')
                    send(p5, {'jsonrpc': '2.0', 'id': 2, 'method': 'status'})
                    self.assertTrue(recv_until(p5, lambda m: m.get('id') == 2)[-1]['result']['in_turn'])
                    send(p5, {'jsonrpc': '2.0', 'id': 3, 'method': 'cancel'})
                    self.assertEqual(recv_until(p5, lambda m: m.get('id') == 3)[-1]['result'], {'ok': True})
                    self.assertEqual(recv_until(p5, lambda m: m.get('id') == 1)[-1]['result']['status'], 'cancelled')
                    # Write a title record so the session file is non-empty and preserved for --resume check
                    send(p5, {'jsonrpc': '2.0', 'id': 't0', 'method': 'title', 'params': {'text': 'hs test'}})
                    recv_until(p5, lambda m: m.get('id') == 't0')
                    # Abrupt peer drop during handshake releases flock immediately
                    send(p5, {'jsonrpc': '2.0', 'id': 4, 'method': 'turn', 'params': {'text': 'hi2'}})
                    b5.wait_ev(2, ev='waiting')
                    sid5 = b5.sessions()[0][:-6]
                    t0 = time.time()
                    p5.stdin.close(); p5.stdout.close()
                    p5.wait(timeout=5)
                    self.assertLess(time.time() - t0, 4.0)
                    r5 = subprocess.run([MINAR, '--rpc', '--resume', sid5], input='',
                                        capture_output=True, text=True, env=b5.env, cwd=b5.cwd, timeout=5)
                    self.assertEqual(r5.returncode, 0, r5.stderr)
                finally:
                    if p5.poll() is None: p5.kill(); p5.wait()
                    for s in (p5.stdin, p5.stdout, p5.stderr):
                        try: s.close()
                        except OSError: pass
            finally: b5.close()

        # 6. P3-8: Non-UTF-8 HOME still emits valid ready frame in --rpc mode (skip on UTF-8-enforcing FS like macOS APFS)
        b6 = Box()
        try:
            bad_home = os.fsencode(b6.home) + b'/sub_\xff'
            try:
                os.makedirs(bad_home, exist_ok=True)
            except OSError:
                bad_home = None
            if bad_home:
                env6 = {os.fsencode(k): os.fsencode(v) for k, v in b6.env.items()}
                env6[b'HOME'] = bad_home
                r6 = subprocess.run([MINAR, '--rpc'], input=b'', capture_output=True, env=env6, cwd=b6.cwd, timeout=5)
                self.assertEqual(r6.returncode, 0, r6.stderr)
                rdy6 = json.loads(r6.stdout.split(b'\n')[0].decode('utf-8'))
                self.assertEqual(rdy6['params']['type'], 'ready')
        finally: b6.close()

        # 7. SIGINT (Ctrl-C) in --rpc mode terminates promptly both when idle and mid-turn, cleaning up socket/empty session/child
        b7 = Box()
        try:
            p7 = start_rpc(b7)
            try:
                recv_until(p7, lambda m: m.get('method') == 'event' and m['params'].get('type') == 'ready')
                p7.send_signal(signal.SIGINT)
                p7.wait(timeout=5)
                self.assertEqual(p7.returncode, -signal.SIGINT)
                self.assertEqual(b7.sessions(), [])  # 0-byte session unlinked
            finally:
                if p7.poll() is None: p7.kill(); p7.wait()
                for s in (p7.stdin, p7.stdout, p7.stderr):
                    try: s.close()
                    except OSError: pass
            p7b = start_rpc(b7)
            try:
                sid7 = recv_until(p7b, lambda m: m.get('method') == 'event' and m['params'].get('type') == 'ready')[-1]['params']['session']
                send(p7b, {'jsonrpc': '2.0', 'id': 1, 'method': 'turn', 'params': {'text': 'HANG'}})
                b7.wait_ev(ev='waiting')
                p7b.send_signal(signal.SIGINT)
                p7b.wait(timeout=5)
                self.assertEqual(p7b.returncode, -signal.SIGINT)
                b7.wait_ev(ev='sigterm', timeout=5)
                r7 = subprocess.run([MINAR, '--rpc', '--resume', sid7], input='',
                                    capture_output=True, text=True, env=b7.env, cwd=b7.cwd, timeout=5)
                self.assertEqual(r7.returncode, 0, r7.stderr)
            finally:
                if p7b.poll() is None: p7b.kill(); p7b.wait()
                for s in (p7b.stdin, p7b.stdout, p7b.stderr):
                    try: s.close()
                    except OSError: pass
        finally: b7.close()

    def test_acp_generic_and_vibe(self):
        import select
        # 1. --driver acp without MINAR_ACP_CMD (or whitespace) fails immediately with no retry
        for bad_cmd in (None, '', '   \t '):
            b0 = Box()
            if bad_cmd is None: b0.env.pop('MINAR_ACP_CMD', None)
            else: b0.env['MINAR_ACP_CMD'] = bad_cmd
            try:
                res, frames = b0.rpc_turn('hi', '--driver', 'acp')
                self.assertEqual(res['status'], 'error')
                notes = [x['params']['text'] for x in frames if x.get('method') == 'event' and x['params'].get('type') == 'note']
                self.assertTrue(any('set MINAR_ACP_CMD' in n for n in notes), notes)
                self.assertFalse(any('retrying in' in n for n in notes), notes)
            finally: b0.close()

        # 2. --driver acp with missing binary exits 127 immediately with no retry
        b1 = Box(MINAR_ACP_CMD='nonexistent-acp-server-xyz')
        try:
            res, frames = b1.rpc_turn('hi', '--driver', 'acp', allow_stderr=True)
            self.assertEqual(res['status'], 'error')
            notes = [x['params']['text'] for x in frames if x.get('method') == 'event' and x['params'].get('type') == 'note']
            self.assertFalse(any('retrying in' in n for n in notes), notes)
        finally: b1.close()

        # 3. --driver vibe preset: vibe-acp, configOptions model negotiation, allow_always preference, two-phase/streaming/single-shot tools
        b2 = Box()
        try:
            res, frames = b2.rpc_turn('VIBE_TOOLS CTX=333', '--driver', 'vibe', '--model', 'devstral-2')
            self.assertEqual(res['status'], 'done')
            st = b2.starts()
            self.assertEqual(len(st), 1)
            self.assertEqual((st[0]['drv'], st[0]['argv']), ('vibe-acp', []))
            msgs = [e['msg'] for e in b2.events(ev='recv')]
            self.assertEqual([m.get('method') for m in msgs[:3]], ['initialize', 'session/new', 'session/set_config_option'])
            self.assertEqual(msgs[2]['params'], {'sessionId': 'v-1', 'configId': 'model', 'value': 'devstral-2'})
            perm = [m for m in msgs if m.get('id') == 600]
            self.assertEqual(perm[0]['result']['outcome'], {'outcome': 'selected', 'optionId': 'allow_always'})
            # Verify live tool_start + tool_end events (each tool started once, completed once with preserved title/input/output)
            tstarts = [(x['params']['name'], x['params']['input']) for x in frames
                       if x.get('method') == 'event' and x['params'].get('type') == 'tool_start']
            tends = [(x['params']['name'], x['params']['input'], x['params']['output']) for x in frames
                     if x.get('method') == 'event' and x['params'].get('type') == 'tool_end']
            self.assertEqual(tstarts, [('bash: ls', 'ls -la'), ('read_file', ''), ('WebSearch', 'acp spec'), ('scalar_t', '42')])
            self.assertEqual(tends, [
                ('bash: ls', 'ls -la', '{"stdout":"a.txt\\n","stderr":"","returncode":0}'),
                ('read_file', 'cat README.md', 'readme body'),
                ('WebSearch', 'acp spec', 'spec-ok'),
                ('scalar_t', '42', 'x'),
            ])
            thinks = [x['params']['text'] for x in frames if x.get('method') == 'event' and x['params'].get('type') == 'think']
            self.assertEqual(thinks, ['vibe thought'])
            self.assertEqual(res['ctx'], 333)
        finally: b2.close()

        # 4. Generic --driver acp via MINAR_ACP_CMD with args + custom category=model configId
        b3 = Box(MINAR_ACP_CMD='exec vibe-acp --custom-flag', FAKE_ACP_MODEL_CFG='llm_model')
        try:
            res, _ = b3.rpc_turn('hi', '--driver', 'acp', '--model', 'm-custom')
            self.assertEqual(res['status'], 'done')
            self.assertEqual((b3.starts()[0]['drv'], b3.starts()[0]['argv']), ('vibe-acp', ['--custom-flag']))
            set_cfg = [e['msg'] for e in b3.events(ev='recv') if e['msg'].get('method') == 'session/set_config_option']
            self.assertEqual(len(set_cfg), 1)
            self.assertEqual(set_cfg[0]['params'], {'sessionId': 'v-1', 'configId': 'llm_model', 'value': 'm-custom'})
        finally: b3.close()

        # 5. Cancelled turn with open tool_call flushes slot cleanly and reuses resident process + --rpc switch between acp/agy/vibe
        b4 = Box(MINAR_ACP_CMD='vibe-acp')
        try:
            p = subprocess.Popen([MINAR, '--rpc', '--driver', 'vibe'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, env=b4.env, cwd=b4.cwd, bufsize=0)
            p._rb = bytearray()
            def send(o): p.stdin.write((json.dumps(o) + '\n').encode()); p.stdin.flush()
            def recv_until(pred, timeout=10.0):
                fd, msgs, end = p.stdout.fileno(), [], time.time() + timeout
                while time.time() < end:
                    while b'\n' in p._rb:
                        nl = p._rb.index(b'\n')
                        line = bytes(p._rb[:nl]); del p._rb[:nl + 1]
                        if not line.strip(): continue
                        m = json.loads(line.decode('utf-8'))
                        msgs.append(m)
                        if pred(m): return msgs
                    r, _, _ = select.select([fd], [], [], min(0.1, max(0.01, end - time.time())))
                    if r:
                        c = os.read(fd, 4096)
                        if not c: break
                        p._rb.extend(c)
                raise AssertionError(f'timeout; got {msgs!r}')
            try:
                recv_until(lambda m: m.get('method') == 'event' and m['params'].get('type') == 'ready')
                send({'jsonrpc': '2.0', 'id': 1, 'method': 'turn', 'params': {'text': 'OPEN_TOOL_CANCEL'}})
                b4.wait_ev(ev='waiting')
                send({'jsonrpc': '2.0', 'id': 2, 'method': 'cancel'})
                recv_until(lambda m: m.get('id') == 2)
                f1 = recv_until(lambda m: m.get('id') == 1)
                self.assertEqual(f1[-1]['result']['status'], 'cancelled')
                # Open tool slot flushed on turn end (output="")
                self.assertTrue(any(x.get('method') == 'event' and x['params'].get('type') == 'tool_end'
                                    and x['params']['name'] == 'bash: sleep' for x in f1), f1)
                # Next turn reuses the same resident vibe-acp process cleanly
                send({'jsonrpc': '2.0', 'id': 3, 'method': 'turn', 'params': {'text': 'next'}})
                f3 = recv_until(lambda m: m.get('id') == 3)
                self.assertEqual(f3[-1]['result']['status'], 'done')
                self.assertEqual(len(b4.starts()), 1)
                # F3 regression: vibe-acp rejects concurrent mid-turn steer -> minar queues and delivers after active prompt
                send({'jsonrpc': '2.0', 'id': 31, 'method': 'turn', 'params': {'text': 'VIBE_STEER_REJECT'}})
                b4.wait_ev(2, ev='waiting')
                send({'jsonrpc': '2.0', 'id': 32, 'method': 'steer', 'params': {'text': 'PLEASE-ALSO-DO-X'}})
                self.assertEqual(recv_until(lambda m: m.get('id') == 32)[-1]['result'], {'ok': True})
                f31 = recv_until(lambda m: m.get('id') == 31)
                self.assertEqual(f31[-1]['result']['status'], 'done')
                self.assertEqual(b4.prompts()[-1], 'PLEASE-ALSO-DO-X')
                # Switch across agy and acp presets via --rpc
                for i, drv in enumerate(('agy', 'acp'), 4):
                    send({'jsonrpc': '2.0', 'id': i, 'method': 'switch', 'params': {'driver': drv}})
                    sw = recv_until(lambda m: m.get('id') == i)[-1]['result']
                    self.assertEqual(sw['driver'], drv)
                p.stdin.close(); p.wait(timeout=10)
                err = p.stderr.read().decode('utf-8', 'replace')
                assert_clean(err); self.assertEqual(err, '')
            finally:
                if p.poll() is None: p.kill(); p.wait()
                for s in (p.stdin, p.stdout, p.stderr):
                    try: s.close()
                    except OSError: pass
        finally: b4.close()

        # 6. F2 regression: preset `exec` prefix ensures agent ignoring EOF+SIGTERM gets SIGKILL with 0 leftover processes
        b5 = Box(FAKE_IGNTERM='1')
        try:
            res5, _ = b5.rpc_turn('hi', '--driver', 'vibe')
            self.assertEqual(res5['status'], 'done')
            pid5 = b5.starts()[0]['pid']
            with self.assertRaises(ProcessLookupError):
                os.kill(pid5, 0)
        finally: b5.close()


if __name__ == '__main__':
    print('minar binary:', MINAR)
    unittest.main(verbosity=2)
