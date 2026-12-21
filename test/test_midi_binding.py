#!/usr/bin/env python3
"""Exercise MIDI bindings without audio or MIDI hardware."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory(prefix='ylc-midi-') as directory:
    temp = Path(directory)
    source = temp / 'probe.c'
    source.write_text(r'''
#include "libs/engine/midi_output.c"
#include <assert.h>
#include <string.h>
static int connected;
int midi_connect_output(midi_endpoint_t destination) {
  assert((uintptr_t)destination == 123);
  connected = 1;
  return 0;
}
void midi_setup(void) {}
void midi_out_setup(void) {}
midi_endpoint_t get_destination_by_name(const char *name) {
  assert(strcmp(name, "Elektron Digitone II MIDI 1") == 0);
  return (midi_endpoint_t)(uintptr_t)123;
}
uint64_t get_tl_tick(void) { assert(connected); return 48000; }
int send_note_on_dur_ts(midi_endpoint_t dest, char channel, char note,
                        char velocity, double duration, uint64_t tick) {
  assert((uintptr_t)dest == 123 && channel == 1 && note == 60);
  assert(velocity == 100 && duration == 0.25 && tick == 48000);
  return 0;
}
int send_cc(midi_endpoint_t dest, char channel, char cc, char value) { return 0; }
int send_midi_start_ts(midi_endpoint_t dest, uint64_t tick) {
  assert(connected && (uintptr_t)dest == 123 && tick == 48000);
  return 0;
}
int send_midi_clock_ts(midi_endpoint_t dest, uint64_t tick) {
  assert(connected && (uintptr_t)dest == 123 && tick == 48000);
  return 0;
}
int send_program_change(midi_endpoint_t dest, uint8_t channel, uint8_t program) {
  assert((uintptr_t)dest == 123 && channel == 1 && program == 16);
  return 7;
}
int send_program_change_ts(midi_endpoint_t dest, uint8_t channel,
                           uint8_t program, uint64_t tick) {
  assert((uintptr_t)dest == 123 && channel == 1 && program == 127);
  assert(tick == 48000);
  return 9;
}
''')
    library = temp / 'probe.so'
    subprocess.run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(source),
                    '-lm', '-o', str(library)], check=True)
    script = temp / 'probe.ylc'
    script.write_text(f'''
let _ = dlopen "{library}";
import libs/engine/bindings/MIDI;
let port = MIDI.midi_open "Elektron Digitone II MIDI 1";
MIDI.send_midi_start_ts port (MIDI.get_tl_tick ());
MIDI.send_midi_clock_ts port (MIDI.get_tl_tick ());
let immediate = MIDI.send_program_change port 0x01 0x10;
let scheduled = MIDI.send_program_change_ts port 0x01 0x7F (MIDI.get_tl_tick ());
print `program={{immediate}} scheduled={{scheduled}}\\n`;
let status = MIDI.midi_note port 1 60. 100 0.25;
print `port={{port}} status={{status}}\\n`;
''')
    result = subprocess.run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)],
                            cwd=ROOT, capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stdout + result.stderr
    assert 'port=123 status=0' in result.stdout, result.stdout
    assert 'program=7 scheduled=9' in result.stdout, result.stdout
    print('MIDI binding passed')
