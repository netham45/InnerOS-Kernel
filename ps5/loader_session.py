"""Session config of the PHASE3_SESSION_MODE loader (patch standalone-70-session-mode.patch).

The loader reads /data/module-loader/session.cfg on every run to learn what to do with the blob next to it:

    mode=iface digest=<64 hex>\\n
    mode=core stage=<0|1|2|none> digest=<64 hex>\\n
    mode=sys call=<n> op=<n> buf=<n> [init=<hex>] digest=<64 hex>\\n   (session LOOP loader: one raw syscall from the resident process)
    mode=end\\n                                   (session LOOP loader only: leave the loop, no blob)

`digest` is the blob header's own digest field, so a stale config can never steer another blob. This module is the host
mirror of the loader's exact grammar (include/loader_session1060.h `session_parse`, cross-checked by
tests/ps5_loader_deploy_host.py against the real C parser).
"""
import re

PATH = '/data/module-loader/session.cfg'
_HEX = '[0-9a-f]{64}'
_IFACE = re.compile(rf'\Amode=iface digest=({_HEX})\n\Z')
_SYS = re.compile(rf'\Amode=sys call=(\d{{1,4}}) op=(\d{{1,5}}) buf=(\d{{1,4}})(?: init=((?:[0-9a-f]{{2}}){{1,64}}))? digest=({_HEX})\n\Z')
_DRV_ITEM = r'\d{1,4}\.\d{1,5}\.\d{1,4}(?:\.(?:[0-9a-f]{2}){1,32})?'
_DRV = rf'{_DRV_ITEM}(?:/{_DRV_ITEM}){{0,3}}'
_END = re.compile(r'\Amode=end\n\Z')
_CORE = re.compile(rf'\Amode=core stage=(none|[0-6])(?: (?:mib|rung)=(\d{{1,4}}))?(?: keep=([01]))?(?: memsurvey=([01]))?(?: dmemwalk=([01]))?(?: memself=([01]))?(?: memproj=([01]))?(?: linger=([01]))?(?: route=([01]))?(?: attach=([01]))?(?: bind=([01]))?(?: prepare=([01]))?(?: noreap=([01]))?(?: ramtest=([01]))?(?: blkprobe=([01]))?(?: drv=({_DRV}))?(?: cpus=(all|game))?(?: pdump=(\d{{1,3}}))? digest=({_HEX})\n\Z')


def _drv_checked(text):
    """`call.op.buf[.hex]` items joined by `/`: the C parser's bounds (call 1..923, op <= 65535, buf <= 4096, init <= 32 bytes and <= buf)."""
    if text is None:
        return None
    for item in text.split('/'):
        parts = item.split('.')
        call, op, buf = int(parts[0]), int(parts[1]), int(parts[2])
        init = parts[3] if len(parts) > 3 else ''
        if not 1 <= call <= 0x39b or op > 0xffff or buf > 4096 or len(init) // 2 > min(32, buf):
            raise ValueError('bad session config')
    return text


def _drv_text(text):
    return _drv_checked(text)


def spec_to_text(spec, digest_hex):
    """spec: `iface`, `core:<0..6>[:mib=<n>][:keep=<0|1>][:memsurvey=<0|1>][:dmemwalk=<0|1>]` (stage 3 = BOOT+HALT, keep=1 skips the HALT) or `core:none`; digest_hex from loader_blob.validate()['digest']."""
    if spec != 'end' and not re.fullmatch(_HEX, digest_hex or ''):
        raise ValueError('digest must be 64 lowercase hex digits')
    if spec == 'end':
        return 'mode=end\n'
    if spec == 'iface':
        return f'mode=iface digest={digest_hex}\n'
    sys_match = re.fullmatch(r'sys:(\d{1,4}):(\d{1,5}):(\d{1,4})(?::([0-9a-f]+))?', spec or '')
    if sys_match:
        call, op, buf, init = sys_match.group(1), sys_match.group(2), sys_match.group(3), sys_match.group(4)
        if not 1 <= int(call) <= 0x39b or int(op) > 0xffff or int(buf) > 4096 or (init and (len(init) % 2 or len(init) // 2 > min(64, int(buf)))):
            raise ValueError(f'bad sys spec {spec!r}: sys:<call 1..923>:<op 0..65535>:<buffer bytes 0..4096>[:<init hex, <= 64 bytes and <= buffer>]')
        return f'mode=sys call={int(call)} op={int(op)} buf={int(buf)}' + (f' init={init}' if init else '') + f' digest={digest_hex}\n'
    match = re.fullmatch(r'core:(none|[0-6])(?::(?:mib|rung)=(\d{1,4}))?(?::keep=([01]))?(?::memsurvey=([01]))?(?::dmemwalk=([01]))?(?::memself=([01]))?(?::memproj=([01]))?(?::linger=([01]))?(?::route=([01]))?(?::attach=([01]))?(?::bind=([01]))?(?::prepare=([01]))?(?::noreap=([01]))?(?::ramtest=([01]))?(?::blkprobe=([01]))?(?::drv=(' + _DRV + r'))?(?::cpus=(all|game))?(?::pdump=(\d{1,3}))?', spec or '')
    if not match or (match.group(1) == 'none' and any(match.groups()[1:])) or (match.group(2) and int(match.group(2)) > 4095):
        raise ValueError(f'unknown session spec {spec!r}: use iface, core:0..core:5[:mib=<n>][:keep=<0|1>] or core:none')
    key = 'rung' if 'rung=' in (spec or '') else 'mib'
    if key == 'rung' and match.group(1) != '6':
        raise ValueError(f'rung= is a stage 6 option: {spec!r}')
    if match.group(17) and match.group(1) not in ('3', '4'):
        raise ValueError(f'cpus= is a stage 3/4 option: {spec!r}')
    options = (f' {key}={match.group(2)}' if match.group(2) else '') + (f' keep={match.group(3)}' if match.group(3) else '') + \
        (f' memsurvey={match.group(4)}' if match.group(4) else '') + (f' dmemwalk={match.group(5)}' if match.group(5) else '') + (f' memself={match.group(6)}' if match.group(6) else '') + (f' memproj={match.group(7)}' if match.group(7) else '') + (f' linger={match.group(8)}' if match.group(8) else '') + (f' route={match.group(9)}' if match.group(9) else '') + (f' attach={match.group(10)}' if match.group(10) else '') + (f' bind={match.group(11)}' if match.group(11) else '') + (f' prepare={match.group(12)}' if match.group(12) else '') + (f' noreap={match.group(13)}' if match.group(13) else '') + (f' ramtest={match.group(14)}' if match.group(14) else '') + (f' blkprobe={match.group(15)}' if match.group(15) else '') + (f' drv={_drv_text(match.group(16))}' if match.group(16) else '')
    if match.group(17):
        options += f' cpus={match.group(17)}'
    if match.group(18):
        if int(match.group(18)) > 255:
            raise ValueError(f'pdump= is a control byte 0..255: {spec!r}')
        options += f' pdump={int(match.group(18))}'
    return f'mode=core stage={match.group(1)}{options} digest={digest_hex}\n'


def parse(text):
    """Return {'mode', 'stage', 'digest'} for a valid config, else raise ValueError. Same acceptance as the C parser."""
    if not isinstance(text, str) or len(text) > 255 or not text.isascii() or any(ord(c) < 0x20 for c in text[:-1]):
        raise ValueError('bad session config')
    if _END.match(text):
        return {'mode': 'end', 'stage': None, 'digest': None}
    match = _IFACE.match(text)
    if match:
        return {'mode': 'iface', 'stage': None, 'digest': match.group(1)}
    match = _SYS.match(text)
    if match:
        if match.group(4) and len(match.group(4)) // 2 > int(match.group(3)):
            raise ValueError('bad session config')
        if not 1 <= int(match.group(1)) <= 0x39b or int(match.group(2)) > 0xffff or int(match.group(3)) > 4096:
            raise ValueError('bad session config')
        return {'mode': 'sys', 'stage': None, 'call': int(match.group(1)), 'op': int(match.group(2)), 'buf': int(match.group(3)), 'init': match.group(4), 'digest': match.group(5)}
    match = _CORE.match(text)
    if match:
        if ' rung=' in text and match.group(1) != '6':
            raise ValueError('bad session config')
        if match.group(17) and match.group(1) not in ('3', '4'):
            raise ValueError('bad session config')
        if match.group(18) and int(match.group(18)) > 255:
            raise ValueError('bad session config')
        return {'mode': 'core', 'stage': match.group(1), 'mib': match.group(2), 'keep': match.group(3), 'memsurvey': match.group(4), 'dmemwalk': match.group(5), 'memself': match.group(6), 'memproj': match.group(7), 'linger': match.group(8), 'route': match.group(9), 'attach': match.group(10), 'bind': match.group(11), 'prepare': match.group(12), 'noreap': match.group(13), 'ramtest': match.group(14), 'blkprobe': match.group(15), 'drv': _drv_checked(match.group(16)), 'cpus': match.group(17), 'pdump': match.group(18), 'digest': match.group(19)}
    raise ValueError('bad session config')
