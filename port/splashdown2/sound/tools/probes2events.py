#!/usr/bin/env python3
"""Turns the log of a headless run made with PS2_IOP_PROBE (see ../README.md, "Recording a run") into the command log
that replay reads.

  probes2events.py run.log events.txt [base]        base: where PS2SOUND.IRX was loaded (hex; --trace-iop prints it), else 5B200
  probes2events.py --probes base                    prints the list for PS2_IOP_PROBE

One line per driver command: time in IOP cycles (1/36864000 s), name(number), 16 argument words. Lines whose name starts with
'*' are not commands but things the emulated driver did by itself; replay uses them to follow the recorded driver's own timing:
  *ServiceVoices                 a pass of the driver's main loop (volume slew and batch execution happen there)
  *PlayStream slot               the stream thread started the stream in this slot (key on)
  *PrivateStopVoice handle       the driver stopped a voice (command, end of a sound, or a stream stop)
  *StopStream slot
  *StreamClock                   the stream thread read the clock for the volume ramp of a stream's voice
Also prints t0: the IOP time of the first sample of the PS2_DUMP_AUDIO file (from the chip's key-on trace, PS2_TRACE_SPU2)."""
import re, sys
at = sys.argv[2:3] if sys.argv[1] == '--probes' else sys.argv[3:4]
B = int(at[0], 16) if at else 0x5B200
names = {0xb464:'SetMasterReverb(2)',0xb60c:'SetMasterVolume(3)',0x968c:'LoadStream(6)',0x9900:'LoadStreamCD(7)',0xa148:'PlaySound(8)',
 0x772c:'StopVoice(9)',0x750c:'PauseVoice(10)',0x72c4:'StopAllVoices(11)',0x7440:'FadeOutAllVoices(12)',0xa93c:'ReverbSound(14)',
 0x780c:'PanVoice(17)',0x7bc8:'PitchVoice(18)',0x7e9c:'VolumeVoice(19)',0x85d8:'ReverbVoice(20)',0x87c0:'SettingsVoice(21)',
 0xaa90:'VolumeGroup(22)',0xaebc:'PauseGroup(23)',0xb0d8:'StopGroup(24)',0xb1f8:'ReverbGroup(25)',0x949c:'LoadSound(4)',
 0x95d4:'LoadSoundCD(5)',0xb888:'ClearMemory(35)',0x90ec:'IsPlaying(37)',0xa9b0:'GetSoundDuration(15)',0xaa20:'GetSoundPitch(16)',
 0x6ee4:'Init(1)',0x926c:'InitMovieSound(26)',0x92ac:'GetMovieSoundBuffer(27)',0x92e0:'StartMovieSound(28)',
 0x9364:'PauseMovieSound(29)',0x9404:'StopMovieSound(30)',0x9464:'GetMovieStatus(31)',0x726c:'AreBatchesWaiting(38)',
 0xb9e8:'ShowMemoryUsed(36)',0x9bb4:'*PlayStream',0xa084:'*StopStream',0x1764:'*ServiceVoices',0x124c:'*PrivateStopVoice',
 0xbc50:'*StreamClock'}
if sys.argv[1] == '--probes':
    print(','.join('%X' % (B + a) for a in names))
    sys.exit()
src, dst = sys.argv[1], sys.argv[2]
out = open(dst, 'w')
writes = open(dst + '.writes', 'w')  # with PS2_TRACE_SPU2=2: the chip's register writes, for replay --writes
lines = open(src, errors='replace').read().split('\n')
probe = re.compile(r'\[iop-probe\] 0x([0-9A-F]+) a0 ([0-9A-F]+) .* time (\d+)')
kon = re.compile(r'\[spu2\] ([0-9.]+) s core (\d) reg 0x1A[02] = 0x([0-9A-F]+)')
plays, kons, n = [], [], 0
# The chip's batches can lag the IOP's clock by one or two (a slice of the IOP runs before the batch that is due). The log is in order, so a
# command that comes before a register write of batch b was heard in batch b at the latest: its time is taken back to that.
chip_t0, held, moved = None, [], 0
def flush(batch=None):
    global moved
    for t, text in held:
        if batch is not None and chip_t0 is not None and t > chip_t0 + batch * 24576: t = chip_t0 + batch * 24576; moved += 1
        out.write('%12d %s\n' % (t, text))
    held.clear()
for i, l in enumerate(lines):
    if l.startswith('[spu2-w] '):
        writes.write(l[9:] + '\n')
        flush(int(l.split()[1]))
        continue
    m = probe.match(l)
    if m:
        name = names.get(int(m.group(1), 16) - B)
        if not name: continue
        if name == '*StreamClock' and not 0x178 <= int(re.search(r' ra ([0-9A-F]+)', l).group(1), 16) - B < 0x1030: continue  # the main thread's
        t = int(m.group(3))
        mem = lines[i + 1].split(':', 1)[1].strip() if i + 1 < len(lines) and lines[i + 1].startswith('[iop-probe]   r') else ''
        if name in ('*ServiceVoices', '*StreamClock'): mem = ''
        elif name == '*PrivateStopVoice': mem = m.group(2)
        elif name in ('*PlayStream', '*StopStream'):
            w = mem.split()
            mem = '%08X' % ((int(w[1], 16) - 0x15020) // 0x6000) if len(w) > 1 else ''
        elif name == 'PlaySound(8)' and mem.split()[1] == '00000000': plays.append(t)
        held.append((t, '%-22s %s' % (name, mem))); n += 1
        continue
    if l.startswith('[spu2] first batch at IOP time '):
        chip_t0 = int(l.split()[-1])
        print('chip-t0 %d (a command\'s register writes come about 2000 cycles after its probe: take 2000 off for replay)' % int(l.split()[-1]))
    m = kon.match(l)
    if m and int(m.group(3), 16): kons.append(float(m.group(1)))
flush()
print('%d lines written to %s, %d taken back to the batch that heard them' % (n, dst, moved))
# the first sound started (PlaySound of a loaded sound) keys its voice on within the same pass
if plays and kons:
    first = [k for k in kons if k > 0.001]
    print('t0 %.6f' % (plays[0] / 36864000.0 - first[0]))
    print('first PlaySound at %.6f s IOP time; key-on trace times (chip time): %s' % (plays[0] / 36864000.0, first[:4]))
