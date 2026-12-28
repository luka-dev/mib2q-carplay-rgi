#!/usr/bin/env python3
"""Execute the actual graft callback ARM with peer-bearing SDK events, and
the worker's lifecycle diagnostics against stubbed btstack imports.
Does not emulate a real Bluetooth connection or validate SDK field semantics.
"""
from pathlib import Path
import struct
import subprocess
import tempfile
from elftools.elf.elffile import ELFFile
from unicorn import Uc,UC_ARCH_ARM,UC_MODE_ARM,UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0,UC_ARM_REG_R1,UC_ARM_REG_R2,UC_ARM_REG_R3,
                               UC_ARM_REG_SP,UC_ARM_REG_LR,UC_ARM_REG_PC,
                               UC_ARM_REG_C1_C0_2,UC_ARM_REG_FPEXC)

HERE=Path(__file__).resolve().parent
STATE,INPUT,STACK,END=0x510000,0x600000,0x710000,0x720000
def main():
    with tempfile.TemporaryDirectory(prefix='rf-peer-arm-') as temp:
        root=Path(temp);src=root/'callback.c'
        src.write_text('#include "'+str(HERE/'graft.c')+'"\n'
            'const u32 test_layout[]={__builtin_offsetof(struct GraftState,channel),'
            '__builtin_offsetof(struct GraftState,queue),'
            '__builtin_offsetof(struct GraftState,peer_valid),sizeof(struct BridgeFrame),'
            '__builtin_offsetof(struct GraftState,cmgr),'
            '__builtin_offsetof(struct GraftState,cmgr_registered),'
            '__builtin_offsetof(struct GraftState,cmgr_held),'
            '__builtin_offsetof(struct GraftState,bridge_ready),'
            '__builtin_offsetof(struct GraftState,client),'
            '__builtin_offsetof(struct GraftState,dial_cmgr),'
            '__builtin_offsetof(struct GraftState,dial_phase),'
            '__builtin_offsetof(struct GraftState,dial_registered),'
            '__builtin_offsetof(struct GraftState,dial_cancelled),'
            '__builtin_offsetof(struct GraftState,local_published)};\n'
            'void test_dial_begin(const u8 *p) { dial_begin(ST, p, BRIDGE_SERVICE_CARPLAY); }\n'
            'void test_dial_tick(void) { dial_tick(ST); }\n'
            'unsigned test_phone_channel(const u8 *p, unsigned n) { return phone_rfcomm_channel(p, n); }\n'
            'void test_cmgr_cb(void *h, u8 ev, int st) { graft_cmgr_callback(h, ev, st); }\n')
        flags=['clang','-target','armv7-none-eabi','-march=armv7-a','-marm','-O2','-ffreestanding','-fno-builtin',
               '-fno-unwind-tables','-fno-asynchronous-unwind-tables','-fno-stack-protector','-fno-pic']
        subprocess.run([*flags,'-c',str(src),'-o',str(root/'graft.o')],check=True)
        subprocess.run([*flags,'-c',str(HERE/'eir.c'),'-o',str(root/'eir.o')],check=True)
        subprocess.run(['ld.lld','-flavor','gnu','-m','armelf','-T',str(HERE/'graft.ld'),
                        '--no-undefined',str(root/'graft.o'),str(root/'eir.o'),'-o',str(root/'graft.elf')],check=True)
        with (root/'graft.elf').open('rb') as f:
            e=ELFFile(f);section=e.get_section_by_name('.graft');code=section.data();base=section['sh_addr']
            symbols=e.get_section_by_name('.symtab')
            fn=symbols.get_symbol_by_name('graft_rf_callback')[0]['st_value']
            cmgr_cb=symbols.get_symbol_by_name('test_cmgr_cb')[0]['st_value']
            worker=symbols.get_symbol_by_name('graft_worker')[0]['st_value']
            lo=symbols.get_symbol_by_name('test_layout')[0]['st_value']-base
            layout = struct.unpack_from('<14I', code, lo)
            (channel, queue, valid, stride, cmgr_off, cmgr_reg_off, cmgr_held_off,
             bridge_ready_off, client, dial_cmgr, phase, dial_registered,
             dial_cancelled, local_published) = layout
            begin, tick, parse = (symbols.get_symbol_by_name(name)[0]['st_value']
                                  for name in ('test_dial_begin', 'test_dial_tick', 'test_phone_channel'))
        u=Uc(UC_ARCH_ARM,UC_MODE_ARM);u.mem_map(0x508000,0x8000);u.mem_write(base,code)
        u.mem_map(STATE,0x20000);u.mem_map(INPUT,0x1000);u.mem_map(STACK-0x10000,0x10000);u.mem_map(END,0x1000)
        def stop(m,a,s,o):
            if a==END:m.emu_stop()
        u.hook_add(UC_HOOK_CODE,stop)
        def word(off):return struct.unpack('<I',u.mem_read(STATE+off,4))[0]
        def event(kind,pointer=0,wrong=False):
            u.mem_write(INPUT,struct.pack('<BBHHBBHHI',kind,0,0,0,0,0,0,0,pointer))
            u.reg_write(UC_ARM_REG_R0,STATE+channel+int(wrong));u.reg_write(UC_ARM_REG_R1,INPUT)
            u.reg_write(UC_ARM_REG_SP,STACK-0x100);u.reg_write(UC_ARM_REG_LR,END)
            u.emu_start(fn,0,count=10000);assert u.reg_read(UC_ARM_REG_PC)==END
        # Place remote at the exact end of mapped memory, with address at +13.
        peer=INPUT+0x1000-19;address=b'\x01\x23\x45\x67\x89\xab';u.mem_write(peer+13,address)
        event(2,peer,wrong=True);assert word(28)==0
        event(2,peer);frame=bytes(u.mem_read(STATE+queue,14))
        assert frame==struct.pack('<BBHI',1,0,6,1)+address and word(28)==1
        assert bytes(u.mem_read(STATE+valid,1))==b'\x01'
        event(4);assert bytes(u.mem_read(STATE+queue+stride,8))==struct.pack('<BBHI',3,0,0,1)
        assert bytes(u.mem_read(STATE+valid,1))==b'\x00'
        event(2);assert bytes(u.mem_read(STATE+queue+2*stride,8))==struct.pack('<BBHI',1,0,0,3)
        event(4)
        u.mem_write(STATE+28,struct.pack('<I',8));event(2,peer);assert word(40)==1
        print('RFCOMM callback ARM: peer6, disconnect, missing identity, wrong channel, queue overflow PASS')
        cmgr_acl_hold(code,base,fn,cmgr_cb,channel,cmgr_off,cmgr_reg_off,cmgr_held_off,bridge_ready_off)
        diagnostics(code,base,fn,worker,channel,local_published)
        outbound(code, base, fn, begin, tick, parse, layout)

# btstack imports the graft calls, by the fixed addresses in graft.c.
RF_ACCEPT,RF_DISCONNECT=0x2774BC,0x277578
CMGR_CREATE_LINK,CMGR_REMOVE_LINK=0x2436AC,0x2432E0
SOCKET,CONNECT,POLL,CLOSE,USLEEP=0x117618,0x117660,0x116D00,0x1174B0,0x116E74
SLOGF,CLOCK_GETTIME=0x11790C,0x116E14

def cmgr_acl_hold(code,base,fn,cmgr_cb,channel,cmgr_off,cmgr_reg_off,cmgr_held_off,bridge_ready_off):
    """Verify CMGR ACL refcount hold on RFCOMM open, event 3/failed-1 clearing, and clean release on close."""
    u=Uc(UC_ARCH_ARM,UC_MODE_ARM);u.mem_map(0x508000,0x8000);u.mem_write(base,code)
    u.mem_map(STATE,0x20000);u.mem_map(INPUT,0x1000);u.mem_map(STACK-0x10000,0x10000);u.mem_map(END,0x1000)
    u.mem_map(0x277000,0x1000);u.mem_map(0x243000,0x1000)
    u.mem_write(STATE+cmgr_reg_off,struct.pack('<I',1))
    u.mem_write(STATE+bridge_ready_off,struct.pack('<I',1))
    created=[];removed=[]
    def on_create(m):
        h=m.reg_read(UC_ARM_REG_R0);addr=bytes(m.mem_read(m.reg_read(UC_ARM_REG_R1),6))
        created.append((h,addr));return 0
    def on_remove(m):
        removed.append(m.reg_read(UC_ARM_REG_R0));return 0
    stubs={RF_ACCEPT:lambda m:2,CMGR_CREATE_LINK:on_create,CMGR_REMOVE_LINK:on_remove}
    def hook(m,a,s,o):
        if a==END:m.emu_stop()
        elif a in stubs:
            m.reg_write(UC_ARM_REG_R0,stubs[a](m)&0xffffffff)
            m.reg_write(UC_ARM_REG_PC,m.reg_read(UC_ARM_REG_LR))
    u.hook_add(UC_HOOK_CODE,hook)
    def event(kind,pointer=0):
        u.mem_write(INPUT,struct.pack('<BBHHBBHHI',kind,0,0,0,0,0,0,0,pointer))
        u.reg_write(UC_ARM_REG_R0,STATE+channel);u.reg_write(UC_ARM_REG_R1,INPUT)
        u.reg_write(UC_ARM_REG_SP,STACK-0x100);u.reg_write(UC_ARM_REG_LR,END)
        u.emu_start(fn,0,count=10000);assert u.reg_read(UC_ARM_REG_PC)==END
    def call_cmgr_cb(ev,st):
        u.reg_write(UC_ARM_REG_R0,STATE+cmgr_off);u.reg_write(UC_ARM_REG_R1,ev);u.reg_write(UC_ARM_REG_R2,st)
        u.reg_write(UC_ARM_REG_SP,STACK-0x100);u.reg_write(UC_ARM_REG_LR,END)
        u.emu_start(cmgr_cb,0,count=10000);assert u.reg_read(UC_ARM_REG_PC)==END
    peer=INPUT+0x800;addr=b'\xaa\xbb\xcc\xdd\xee\xff';u.mem_write(peer+13,addr)
    # 1. RFEVENT_OPEN_IND (1) accepted -> immediately holds CMGR ACL with peer6
    event(1,peer)
    assert created==[(STATE+cmgr_off,addr)],created
    assert struct.unpack('<I',u.mem_read(STATE+cmgr_held_off,4))[0]==1
    # 2. CMGR event 2 (ACL-up notice) must NOT clear hold; event 3 (ACL loss) MUST clear hold!
    call_cmgr_cb(2,0)
    assert struct.unpack('<I',u.mem_read(STATE+cmgr_held_off,4))[0]==1
    call_cmgr_cb(3,0)
    assert struct.unpack('<I',u.mem_read(STATE+cmgr_held_off,4))[0]==0
    # 3. Re-acquire on RFEVENT_OPEN (2), then test event 1 failure (status=1) clears hold
    event(2,peer)
    assert len(created)==2 and struct.unpack('<I',u.mem_read(STATE+cmgr_held_off,4))[0]==1
    call_cmgr_cb(1,0)
    assert struct.unpack('<I',u.mem_read(STATE+cmgr_held_off,4))[0]==1
    call_cmgr_cb(1,1)
    assert struct.unpack('<I',u.mem_read(STATE+cmgr_held_off,4))[0]==0
    # 4. Normal acquire + RFEVENT_CLOSED (4) releases CMGR ACL once; duplicate event 4 is a no-op
    event(4)
    event(1,peer)
    event(4);event(4)
    assert removed==[STATE+cmgr_off],removed
    assert struct.unpack('<I',u.mem_read(STATE+cmgr_held_off,4))[0]==0
    # 5. Rejected RFEVENT_OPEN_IND (bridge_ready=0) never holds CMGR ACL
    u.mem_write(STATE+bridge_ready_off,struct.pack('<I',0))
    event(1,peer)
    assert len(created)==3 and len(removed)==1
    print('CMGR ACL refcount hold/release ARM: open_ind hold, event 3/fail-1 clear, event 2 ignored, close release PASS')

def diagnostics(code,base,fn,worker,channel,local_published):
    """Open/connect/disconnect and bridge transitions reach slogger as a few
    bounded lines; data events and idle retries add none."""
    u=Uc(UC_ARCH_ARM,UC_MODE_ARM);u.mem_map(0x508000,0x8000);u.mem_write(base,code)
    u.mem_map(STATE,0x20000);u.mem_map(INPUT,0x1000);u.mem_map(STACK-0x10000,0x10000);u.mem_map(END,0x1000)
    u.mem_map(0x116000,0x2000);u.mem_map(0x277000,0x1000)
    u.mem_map(0x27a000,0x1000)
    u.mem_write(STATE+local_published,struct.pack('<I',1))
    # The worker's block copies are NEON (as in the build before diagnostics).
    u.reg_write(UC_ARM_REG_C1_C0_2,u.reg_read(UC_ARM_REG_C1_C0_2)|(0xf<<20))
    u.reg_write(UC_ARM_REG_FPEXC,0x40000000)
    lines=[];calls=[];world={'socket':-1,'poll':-1,'seconds':100,'sleeps':0,'limit':0,'accept':[],'advance':{}}
    def text(address):
        out=b''
        while True:
            byte=bytes(u.mem_read(address+len(out),1))
            if byte==b'\0':return out.decode()
            out+=byte
    def slog(m):
        fmt=text(m.reg_read(UC_ARM_REG_R2));sp=m.reg_read(UC_ARM_REG_SP)
        values=[m.reg_read(UC_ARM_REG_R3)]+list(struct.unpack('<12I',m.mem_read(sp,48)))
        out='';i=0
        while i<len(fmt):
            if fmt[i]!='%':out+=fmt[i];i+=1;continue
            j=i+1
            while fmt[j] in '0123456789':j+=1
            value=values.pop(0);kind=fmt[j]
            if kind=='s':out+=text(value)
            elif kind=='d':out+=str(value-(1<<32) if value>>31 else value)
            elif kind=='u':out+=str(value)
            elif kind=='x':out+=format(value,'0'+fmt[i+2:j]+'x' if fmt[i+1]=='0' else 'x')
            else:raise AssertionError(fmt)
            i=j+1
        lines.append((m.reg_read(UC_ARM_REG_R1),out));return 0
    def clock(m):
        m.mem_write(m.reg_read(UC_ARM_REG_R1),struct.pack('<II',world['seconds'],0));return 0
    def sleep(m):
        world['sleeps']+=1;world['seconds']+=world['advance'].get(world['sleeps'],0)
        if world['sleeps']>=world['limit']:m.emu_stop()
        return 0
    def accept(m):world['accept'].append(m.reg_read(UC_ARM_REG_R1));return 2
    stubs={SLOGF:slog,CLOCK_GETTIME:clock,USLEEP:sleep,RF_ACCEPT:accept,RF_DISCONNECT:lambda m:0,
           SOCKET:lambda m:world['socket'],CONNECT:lambda m:0,POLL:lambda m:world['poll'],CLOSE:lambda m:0,
           0x27a2ac:lambda m:0,0x27a220:lambda m:0}
    def hook(m,address,size,data):
        if address==END:m.emu_stop()
        elif address in stubs:
            calls.append(address)
            m.reg_write(UC_ARM_REG_R0,stubs[address](m)&0xffffffff)
            m.reg_write(UC_ARM_REG_PC,m.reg_read(UC_ARM_REG_LR))
    u.hook_add(UC_HOOK_CODE,hook)
    def event(kind,pointer=0,status=0,detail=0,reason=0):
        u.mem_write(INPUT,struct.pack('<BBHHBBHHI',kind,0,status,detail,reason,0,3,0,pointer))
        u.reg_write(UC_ARM_REG_R0,STATE+channel);u.reg_write(UC_ARM_REG_R1,INPUT)
        u.reg_write(UC_ARM_REG_SP,STACK-0x100);u.reg_write(UC_ARM_REG_LR,END)
        u.emu_start(fn,0,count=20000);assert u.reg_read(UC_ARM_REG_PC)==END
    def work(sleeps):
        world['sleeps']=0;world['limit']=sleeps;del lines[:]
        u.reg_write(UC_ARM_REG_R0,0);u.reg_write(UC_ARM_REG_SP,STACK-0x100);u.reg_write(UC_ARM_REG_LR,END)
        u.emu_start(worker,0,count=2000000);assert world['sleeps']==sleeps
        return [line for _,line in lines]
    peer=INPUT+0x800;u.mem_write(peer+13,b'\x01\x23\x45\x67\x89\xab')
    payload=INPUT+0x900;u.mem_write(payload,b'abc')
    # The callback itself never logs: it records, the worker prints.
    for _ in range(9):event(1)              # Daemon absent: every open is refused.
    assert world['accept']==[0]*9 and SLOGF not in calls
    out=work(8)                             # Eight idle connect retries.
    refused=[line for line in out if 'rfcomm open REJECT' in line]
    assert [line.split('rejects=')[1] for line in refused]==['9']*5,out  # 1,2,3,4,8 of 9
    assert all('bridge=0 overflow=0 rc=2' in line for line in refused)
    assert out.count('[cp-graft] bridge waiting for daemon on 127.0.0.1:57342; rfcomm opens refused')==1
    assert len(out)==6,out                  # The outage itself is one line.
    # Daemon back: one line for the bridge, then accept/connect/disconnect.
    world['socket']=5;world['poll']=0
    world['limit']=0;world['sleeps']=0;del lines[:]
    u.reg_write(UC_ARM_REG_R0,0);u.reg_write(UC_ARM_REG_SP,STACK-0x100);u.reg_write(UC_ARM_REG_LR,END)
    u.emu_start(worker,0,count=3000)        # Connects and enters its poll loop.
    assert [line for _,line in lines]==['[cp-graft] bridge up channel=0 gen=0 linked=0 rejects=9'],lines
    del world['accept'][:]
    event(1);event(2,peer);event(5,payload);event(5,payload);event(4,0,status=7,detail=258,reason=19);event(4)
    assert world['accept']==[1]
    # The emulated worker cannot be resumed, so a fresh one reconnects (one
    # more "bridge up"), drains the ring, and then loses the daemon socket.
    world['poll']=-1
    out=work(1)
    assert out==['[cp-graft] rfcomm open accept bridge=1 overflow=0 rc=2 accepts=1 rejects=9',
                 '[cp-graft] rfcomm connected gen=1 peer=01:23:45:67:89:ab id=1 queued',
                 '[cp-graft] rfcomm disconnected gen=1 status=7 detail=258 reason=19',
                 '[cp-graft] bridge up channel=0 gen=2 linked=0 rejects=9',
                 '[cp-graft] bridge down cause=2 linked=0; rfcomm idle'],out
    severities=[level for level,_ in lines];assert severities==[5,5,5,5,3],severities
    # A flapping bridge is capped per window, and the loss is stated afterwards.
    world['advance']={50:10}                # 50 flaps in one window, then the next.
    out=work(51)
    assert len(out)==27 and all('bridge up' in line or 'bridge down' in line for line in out[:24]),out
    assert out[24]=='[cp-graft] 76 diagnostic lines withheld',out[24:]
    world['advance']={}
    # A burst larger than the ring is counted, not blocked on.
    world['seconds']+=10
    for _ in range(20):event(2,peer);event(4)
    out=work(1)
    assert '[cp-graft] 24 rfcomm events not recorded (ring full)' in out,out
    print('graft diagnostics ARM: open accept/reject, connect, disconnect, bridge up/down/waiting, '
          'sparse rejects, 24-line window, ring overflow; no line from data events PASS')

def outbound(code, base, callback, begin, tick, parse, layout):
    server, queue, _, stride, _, _, _, ready, client, handler, phase, registered, cancelled, _ = layout
    emu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    for addr, size in [(base, 0x8000), (STATE, 0x20000), (INPUT, 0x1000),
                       (STACK - 0x10000, 0x10000), (END, 0x1000)]:
        emu.mem_map(addr, size)
    emu.mem_write(base, code)
    emu.reg_write(UC_ARM_REG_C1_C0_2, emu.reg_read(UC_ARM_REG_C1_C0_2) | (0xf << 20))
    emu.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
    address = b"\x54\xd4\xa9\x52\xe2\xf8"
    remote = INPUT + 0x400
    response = INPUT + 0x800
    response_data = bytes.fromhex("00 15 35 13 35 11 09 00 04 35 0c 35 03 19 01 00 35 05 19 00 03 08 0b 00")
    emu.mem_write(INPUT, address)
    emu.mem_write(remote + 12, b"\x01" + address)
    emu.mem_write(remote + 0x26, b"\x03")
    emu.mem_write(response, response_data)
    emu.mem_write(STATE + ready, struct.pack("<I", 1))
    emu.mem_write(STATE + registered, struct.pack("<I", 1))
    query = None
    query_callback = None
    acl_ready = False
    opened = []
    removed = []

    def word(addr):
        return struct.unpack("<I", emu.mem_read(addr, 4))[0]

    def call(fn, *args):
        for reg, arg in zip((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3), args):
            emu.reg_write(reg, arg)
        emu.reg_write(UC_ARM_REG_SP, STACK - 0x100)
        emu.reg_write(UC_ARM_REG_LR, END)
        emu.emu_start(fn, 0, count=20000)
        assert emu.reg_read(UC_ARM_REG_PC) == END
        return emu.reg_read(UC_ARM_REG_R0)

    def create(h, addr, _, __):
        assert h == STATE + handler
        assert bytes(emu.mem_read(addr, 6)) == address
        return 2

    def submit(q, mode, _, __):
        nonlocal query, query_callback
        assert mode == 0 and word(q + 8) == remote
        assert bytes(emu.mem_read(q + 0x0c, 1)) == b"\x06"
        assert bytes(emu.mem_read(word(q + 0x10), 26)) == bytes.fromhex(
            "35 11 1c 00 00 00 00 de ca fa de de ca de af de ca ca fe 02 a0 35 03 09 00 04")
        query, query_callback = q, word(q + 0x18)
        return 2

    def clock(_, ts, __, ___):
        emu.mem_write(ts, struct.pack("<II", 100, 0))
        return 0

    def rf_open(rd, ch, storage, credits):
        assert (rd, ch, storage, credits) == (remote, 11, STATE + client, 4)
        opened.append(ch)
        return 2

    stubs = {CMGR_CREATE_LINK: create, CMGR_REMOVE_LINK: lambda h, *_: removed.append(h) or 0,
             0x2427f0: lambda *_: remote if acl_ready else 0,
             0x1d0d88: submit, 0x277644: rf_open, CLOCK_GETTIME: clock,
             RF_DISCONNECT: lambda *_: 2}

    for page in {addr & ~0xfff for addr in stubs}:
        emu.mem_map(page, 0x1000)

    def hook(m, pc, _, __):
        if pc == END:
            m.emu_stop()
        elif pc in stubs:
            args = [m.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)]
            m.reg_write(UC_ARM_REG_R0, stubs[pc](*args))
            m.reg_write(UC_ARM_REG_PC, m.reg_read(UC_ARM_REG_LR))

    emu.hook_add(UC_HOOK_CODE, hook)
    assert call(parse, response, len(response_data)) == 11
    assert call(parse, response, len(response_data) - 1) == 0
    for at, val in [(22, 0), (22, 31), (23, 1), (10, 0x0d), (5, 0x10)]:
        emu.mem_write(response + at, bytes([val]))
        assert call(parse, response, len(response_data)) == 0
        emu.mem_write(response + at, response_data[at:at + 1])

    def finish_sdp():
        emu.mem_write(query + 0x30, struct.pack("<IH", response, len(response_data)))
        emu.mem_write(INPUT + 0x100, struct.pack("<BBHII", 0x46, 0, 0, 0, query))
        call(query_callback, INPUT + 0x100)

    def rf_event(role, kind, data=0):
        emu.mem_write(INPUT + 0x100, struct.pack("<BBHHBBHHI", kind, 0, 0, 0, 0, 0, 3, 0, data))
        call(callback, STATE + role, INPUT + 0x100)

    call(begin, INPUT)
    call(tick)
    assert query is None
    acl_ready = True
    call(tick)
    assert query is not None
    finish_sdp()
    rf_event(client, 2, remote)
    assert opened == [11]
    assert bytes(emu.mem_read(STATE + queue, 14)) == struct.pack("<BBHI", 1, 0, 6, 1) + address
    rf_event(server, 4)
    assert word(STATE + 28) == 1
    rf_event(client, 4)
    call(tick)
    assert bytes(emu.mem_read(STATE + queue + stride, 8)) == struct.pack("<BBHI", 3, 0, 0, 1)
    assert removed == [STATE + handler]

    call(begin, INPUT)
    call(tick)
    rf_event(server, 2, remote)  # The passive role wins while SDP is in flight.
    assert word(STATE + cancelled) == 1
    finish_sdp()
    call(tick)
    assert opened == [11] and word(STATE + phase) == 0
    assert removed == [STATE + handler] * 2
    assert bytes(emu.mem_read(STATE + queue + 2 * stride, 14)) == struct.pack("<BBHI", 1, 0, 6, 3) + address
    print("Outbound RFCOMM ARM: CMGR hold, phone SDP, discovered channel, client close, passive race PASS")

if __name__=='__main__':main()
