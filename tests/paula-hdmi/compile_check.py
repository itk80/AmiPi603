#!/usr/bin/env python3
"""MPL-2.0. BE compiler checks + exact disabled bus section/relocation comparison."""
import pathlib
import re
import struct
import subprocess
import sys
ROOT = pathlib.Path(__file__).resolve().parents[2]
FORK = ROOT/'firmware'
OUT = pathlib.Path(sys.argv[1])
COMMON = ['clang','--target=aarch64_be-none-elf','-ffreestanding','-fno-builtin','-mno-outline-atomics',
          '-O2','-Wall','-Wextra','-Werror','-DPPC_BOARD=1','-DPPC_HDMI_AUDIO=1',
          '-I'+str(FORK/'include'),'-I'+str(FORK/'src/raspi'),'-I'+str(FORK/'src/pistorm'),'-I'+str(FORK/'src/pistorm/../raspi'),'-I'+str(FORK/'external/libdeflate')]
list_headers = all((FORK/'include'/name).is_file() for name in ('nodes.h','lists.h'))
if not list_headers:
    print('SKIP RC/bus/RTG/V3D firmware call-site compile: inherited list headers withheld pending licence review')
CALL = ['-std=gnu23','-Wno-asm-operand-widths','-Wno-unused-function','-D_REGLOCK_H','-DPISTORM','-DPISTORM_ANY_MODEL']
# ps_protocol.c includes the stealth FPGA image, which CMake turns into a header: a stand-in is enough to compile it.
(OUT/'firmware_ps32_stealth.bin.gz.h').write_text('static const unsigned char firmware_ps32_stealth_bin_gz[] = {0};\n'
                                                   'static const unsigned int firmware_ps32_stealth_bin_gz_len = 1;\n')
COMMON += ['-I'+str(OUT)]
for feature in (0,1):
    for name in ('audio_perf','paula_model','paula_filter','paula_hdmi','hdmi_audio','hdmi_audio_signal','hdmi_audio_dma'):
        subprocess.run(COMMON+['-std=gnu11','-mgeneral-regs-only',f'-DPPC_PAULA_HDMI={feature}',
                       '-c',str(FORK/f'src/raspi/{name}.c'),'-o',str(OUT/f'{name}-{feature}.o')],check=True)
    for name in (('raspi/rc','pistorm/ps_protocol') if list_headers else ()):
        subprocess.run(COMMON+CALL+[f'-DPPC_PAULA_HDMI={feature}','-c',str(FORK/f'src/{name}.c'),
                       '-o',str(OUT/f'{pathlib.Path(name).name}-{feature}.o')],check=True)
for boot in (0,1):
    subprocess.run(COMMON+['-std=gnu11','-mgeneral-regs-only','-DPPC_PAULA_HDMI=1',
                   f'-DPPC_PAULA_HDMI_AUTOSTART={boot}', '-c',str(FORK/'src/raspi/paula_hdmi.c'),
                   '-o',str(OUT/f'autostart-{boot}.o')],check=True)
print('PASS AArch64 BE Paula autostart ON/OFF compilation')
if list_headers:
    for feature in (0,1):
        subprocess.run(COMMON+['-std=gnu23','-D_REGLOCK_H','-DPPC_V3D=1',f'-DPPC_PAULA_HDMI={feature}',
                       '-c',str(FORK/'src/boards/rtg.c'),'-o',str(OUT/f'rtg-gate-{feature}.o')],check=True)
    # Compile instrumented V3D with Paula ON too (HDMI-only check compiles it out).
    for feature in (0,1):
        subprocess.run(COMMON+['-std=gnu11','-D_REGLOCK_H','-DPPC_V3D=1',f'-DPPC_PAULA_HDMI={feature}',
                       '-c',str(FORK/'src/raspi/v3d.c'),'-o',str(OUT/f'v3d-perf-{feature}.o')],check=True)
# Inspect emitted assembly too: core 2 must retain the GPR-only contract.
for name in ('audio_perf','paula_model','paula_filter','paula_hdmi','hdmi_audio','hdmi_audio_dma'):
    assembly=OUT/f'{name}.s'
    subprocess.run(COMMON+['-std=gnu11','-mgeneral-regs-only','-DPPC_PAULA_HDMI=1',
                   '-S',str(FORK/f'src/raspi/{name}.c'),'-o',str(assembly)],check=True)
    instructions='\n'.join(line.split('//')[0] for line in assembly.read_text().splitlines()
                           if line.startswith('\t') and not line.lstrip().startswith('.'))
    assert not re.search(r'\b(?:[vqdshb](?:[12]?\d|3[01]))\b',instructions),name
    assert not re.search(r'^\s*f[a-z]+\s',instructions,re.M),name
print('PASS model/filter/worker emitted AArch64 assembly has no FP/SIMD registers or FP instructions')
# Compile the bridge adapter branch too; its enable/snapshot is explicitly refused.
if list_headers:
    for feature in (0,1):
        subprocess.run(COMMON+CALL+[f'-DPPC_PAULA_HDMI={feature}','-DPISTORM_BRIDGE=1','-c',
                       str(FORK/'src/pistorm/ps_protocol.c'),'-o',str(OUT/f'bridge-{feature}.o')],check=True)
# Optional source baseline; public exports intentionally contain no history.
import os
baseline_input = os.environ.get('PAULA_BUS_BASELINE') if list_headers else None
if baseline_input:
    baseline = pathlib.Path(baseline_input)
    subprocess.run(COMMON+CALL+['-DPPC_PAULA_HDMI=0','-c',str(baseline),'-o',str(OUT/'ps_protocol-baseline.o')],check=True)
else:
    print('SKIP historical bus comparison: PAULA_BUS_BASELINE not supplied')
def sections(path):
    d=path.read_bytes(); assert d[:6] == b'\x7fELF\x02\x02' and struct.unpack_from('>H',d,18)[0]==183
    off=struct.unpack_from('>Q',d,40)[0]; size,count,namesidx=struct.unpack_from('>HHH',d,58)
    entries=[struct.unpack_from('>IIQQQQIIQQ',d,off+i*size) for i in range(count)]
    names=entries[namesidx]; names=d[names[4]:names[4]+names[5]]
    result={}
    for ent in entries:
        name=names[ent[0]:].split(b'\0')[0].decode()
        result[name]=(ent,d[ent[4]:ent[4]+ent[5]] if ent[1]!=8 else b'')
    return result
for path in OUT.glob('*.o'): sections(path)
for name in ('audio_perf','paula_model','paula_filter','paula_hdmi'):
    for section,(header,_) in sections(OUT/f'{name}-0.o').items():
        if header[2]&2: assert not header[5],(name,section)
if baseline_input:
    old,new = sections(OUT/'ps_protocol-baseline.o'),sections(OUT/'ps_protocol-0.o')
    for name,(header,data) in old.items():
        if header[2]&2:
            assert (header[5],data)==(new[name][0][5],new[name][1]),f'disabled bus changed: {name}'
    # Symbol indexes may change with file-name symbol only; here require relocations
    # byte-identical too, so no concealed call target differences are accepted.
    for name in old:
        if name.startswith('.rela'):
            assert old[name][1]==new[name][1],f'disabled relocation changed: {name}'
s=(FORK/'src/pistorm/ps_protocol.c').read_text()
adapter=(FORK/'src/pistorm/paula_bus.inc').read_text()
assert '0x8000|(value&0x020f)' in adapter and 'paulaBusSeed(0xdff002,SIZE_WORD)' in adapter
assert 'paulaBusSeed(0xbfe001,SIZE_BYTE)' in adapter
assert 'BUS_LOCK;' not in adapter and 'wait_txn(' not in adapter and 'ps_read_' not in adapter
assert 'paula_bus.inc' in s and s.count('paulaBusResetBegin();')==4 and s.count('paulaBusResetEnd();')==2
rtg=(FORK/'src/boards/rtg.c').read_text()
assert 'paulaHdmiGuestDisplay(fb && v.pitch >= row' in rtg
assert rtg.index('init_display(sz, &base, &fb_pitch);')<rtg.index('paulaHdmiGuestDisplay(fb &&')
assert rtg.count('paulaHdmiGuestDisplay(0);')==2
assert s.count('PAULA_WRITE(address,') == 15
# The fifteenth is the PiStorm16 write, only with PPC_PAULA_PS16, issued once after its REG_ADDR_HI.
fn=s.split('void ps16_write_access(',1)[1].split('\n}',1)[0]
assert fn.count('PAULA_WRITE(address,')==1 and fn.index('REG_ADDR_HI, TXN_WRITE')<fn.index('#if PPC_PAULA_PS16')<fn.index('PAULA_WRITE(')<fn.index('#endif')
assert s.count('paulaHdmiService();') == 2
assert s.count('paulaHdmiReset();') == 3
assert 'if (write) { PAULA_WRITE(addr, value, (unsigned)size); }' in s
# Verify each wide-word payload is hooked exactly where the hardware is issued.
for suffix in ('_2s',''):
    for width,payloads in (('', ['data']),('_64',['data >> 32','data']),('_128',['data.hi >> 32','data.hi','data.lo >> 32','data.lo'])):
        fn=s.split('void ps32_do_write_access'+width+suffix+'(',1)[1].split('\n}',1)[0]
        actual=re.findall(r'PAULA_WRITE\(address, \(uint32_t\)\((.*?)\), (.*?)\);',fn)
        assert actual==[(v,'4' if width else 'size + 1') for v in payloads]
        assert fn.count('REG_ADDR_HI, TXN_WRITE')==len(actual) and 'BUS_GUARD;' in fn
print('PASS BE AArch64: model/worker/HDMI ON/OFF; disabled new objects allocate zero bytes')
if list_headers: print('PASS RC/bus/RTG/V3D firmware call-site compile ON/OFF')
if baseline_input: print('PASS disabled bus matches the supplied baseline')
print('PASS 14 regular/two-slot/wide hardware issue hooks, bridge hook, two core-2 services, reset hooks')
print('PASS owner DMACONR seed semantics preserved; bounded CIA/read adapter; protocol/reset and guest-RTG hooks')
# Configure only the real option block in a tiny CMake project: no toolchain,
# download, ROM build or deployment. Tests automatic sink dependency/defaults.
cmake=(FORK/'CMakeLists.txt').read_text()
block=cmake[cmake.index('option(ENABLE_DISASM'):cmake.index('option(ENABLE_SWD_68K')]
project=OUT/'cmake-options'; project.mkdir(exist_ok=True)
(project/'CMakeLists.txt').write_text('cmake_minimum_required(VERSION 3.14)\nproject(OptionCheck NONE)\n'+block+
    '\nfile(WRITE "${CMAKE_BINARY_DIR}/options.txt" "${PPC_PAULA_HDMI};${PPC_HDMI_AUDIO};${PPC_PAULA_CLOCK_HZ};${PPC_PAULA_HDMI_AUTOSTART}")\n')
for feature in (0,1):
    dest=OUT/f'options-{feature}'
    command=['cmake','-S',str(project),'-B',str(dest)]
    if feature: command+=['-DPPC_PAULA_HDMI=ON']
    subprocess.run(command,check=True,stdout=subprocess.DEVNULL)
    expected='ON;ON;3546895;OFF' if feature else 'OFF;OFF;3546895;OFF'
    assert (dest/'options.txt').read_text()==expected
print('PASS CMake default OFF and Paula ON automatically enables HDMI sink; PAL clock default')

dest=OUT/'options-boot'
subprocess.run(['cmake','-S',str(project),'-B',str(dest),'-DPPC_PAULA_HDMI_AUTOSTART=ON'],
               check=True,stdout=subprocess.DEVNULL)
assert (dest/'options.txt').read_text()=='ON;ON;3546895;ON'
print('PASS autostart default OFF; autostart ON enables Paula and HDMI dependencies')
