#!/usr/bin/env python3
"""Render real OpenAL loopback audio to qualify nonzero room rolloff units.

The engine source is checked to give OpenAL those units. The rendering half
needs an OpenAL Soft library (the staged one by default) and is reported as
skipped without one; --require-provider makes that a failure. No playback
endpoint, microphone, input events or installed assets are used.
"""
import argparse
import ctypes as C
import hashlib
import json
import math
import os
from pathlib import Path
import random
import struct

from sound_settings import body

ROOT = Path(__file__).resolve().parents[2]


def in_order(text, tokens):
    """Every token occurs in text, each after the one before it."""
    at = 0
    for token in tokens:
        at = text.find(token, at)
        if at < 0:
            return False
        at += len(token)
    return True


def production_checks():
    """The engine source gives OpenAL the units and gains the rendering half qualifies."""
    header = (ROOT / 'src/sound/OpenAL/AL_SoundVoice.h').read_text(encoding='utf-8')
    voice = (ROOT / 'src/sound/OpenAL/AL_SoundVoice.cpp').read_text(encoding='utf-8')
    checks = {}
    # The production setter must send the sanitized authored radius, including
    # when source-radius spatialization is unavailable on an older provider.
    # It skips a radius the source already has.
    checks['production_reference'] = in_order(body(header, 'void\t\tSetInnerRadius('), (
        'idSoundVoice_Base::SetInnerRadius( r );', 'const float refDistance = Max( innerRadius, 0.001f );',
        'if( openalSource != 0 && ( !appliedRefDistanceValid || appliedRefDistance != refDistance ) )',
        'alSourcef( openalSource, AL_REFERENCE_DISTANCE, refDistance );',
        'appliedRefDistance = refDistance;', 'appliedRefDistanceValid = true;', 'ApplySourceRadius();'))
    # So what it skips must be true of the source: each Create sends the reset radius
    # and records it, and a destroyed source leaves nothing recorded.
    checks['production_reference_reset'] = in_order(body(voice, 'void idSoundVoice_OpenAL::ResetSourceMixState()'), (
        'innerRadius = 32.0f;', 'const float refDistance = Max( innerRadius, 0.001f );',
        'alSourcef( openalSource, AL_REFERENCE_DISTANCE, refDistance );',
        'appliedRefDistance = refDistance;', 'appliedRefDistanceValid = true;'))
    checks['production_reference_forgotten'] = (
        'appliedRefDistanceValid = false;' in body(voice, 'void idSoundVoice_OpenAL::InvalidateOpenALStateCache()') and
        in_order(body(voice, 'void idSoundVoice_OpenAL::DestroyInternal()'), ('openalSource = 0;', 'InvalidateOpenALStateCache();')))
    # Only a centre-routed voice applies the rolloff itself, to both sends, from the
    # reverb in the slot each send feeds and the same reference distance.
    checks['production_centre_rolloff'] = in_order(body(voice, 'void idSoundVoice_OpenAL::ApplyWetDryRouting('), (
        'const float distance = ( ( applyAirAbsorption || centerRouting ) && position.LengthSqr() > 0.0f ) ? position.LengthFast() : 0.0f;',
        'float primaryRolloffGain = 1.0f;', 'float areaRolloffGain = 1.0f;',
        'if( centerRouting )', 'const float reference = Max( innerRadius, 0.001f );',
        'primaryRolloffGain = SoundReverb_RoomRolloffGain( distance, reference, hardware.GetReverbSlotRoomRolloff( hardware.GetPrimaryReverbSlot() ) );',
        'areaRolloffGain = SoundReverb_RoomRolloffGain( distance, reference, hardware.GetReverbSlotRoomRolloff( reverbAreaSlot ) );',
        '* eaxPrimaryGain * primaryRolloffGain;', '* eaxAreaGain * areaRolloffGain;'))
    return checks


def loopback_checks(library):
    """RMS levels rendered through the library's loopback device, and what they must show."""
    if os.name == 'nt':
        dll_directory = os.add_dll_directory(str(library.parent))
    al = C.CDLL(str(library))

    def fn(name, result, *params):
        call = getattr(al, name)
        call.restype, call.argtypes = result, params
        return call

    ptr, uint, integer, floating = C.c_void_p, C.c_uint, C.c_int, C.c_float
    getproc = fn('alcGetProcAddress', ptr, ptr, C.c_char_p)
    loopopen = C.CFUNCTYPE(ptr, C.c_char_p)(getproc(None, b'alcLoopbackOpenDeviceSOFT'))
    render = C.CFUNCTYPE(None, ptr, ptr, integer)(getproc(None, b'alcRenderSamplesSOFT'))
    create = fn('alcCreateContext', ptr, ptr, C.POINTER(integer))
    current = fn('alcMakeContextCurrent', C.c_char, ptr)
    destroy = fn('alcDestroyContext', None, ptr)
    close = fn('alcCloseDevice', C.c_char, ptr)
    error = fn('alGetError', integer)
    source_i = fn('alSourcei', None, uint, integer, integer)
    source_f = fn('alSourcef', None, uint, integer, floating)
    source_3f = fn('alSource3f', None, uint, integer, floating, floating, floating)
    source_3i = fn('alSource3i', None, uint, integer, integer, integer, integer)
    effect_i = fn('alEffecti', None, uint, integer, integer)
    effect_f = fn('alEffectf', None, uint, integer, floating)
    slot_i = fn('alAuxiliaryEffectSloti', None, uint, integer, integer)
    filter_i = fn('alFilteri', None, uint, integer, integer)
    filter_f = fn('alFilterf', None, uint, integer, floating)
    upload = fn('alBufferData', None, uint, integer, ptr, integer, integer)
    play = fn('alSourcePlay', None, uint)
    enum = fn('alGetEnumValue', integer, C.c_char_p)
    rng = random.Random(42)
    noise = [rng.randint(-4096, 4096) for _ in range(24000)]
    pcm = (C.c_short * 24000)(*noise)
    # The engine's centre routing at fraction 1: the mono sample in FC of a 5.1
    # buffer (FL FR FC LFE SL SR) played through direct channels.
    centre = (C.c_short * (24000 * 6))()
    for index, value in enumerate(noise):
        centre[index * 6 + 2] = value

    def measure(reference, distance, rolloff, wet=True, routed=False, send_gain=1.0, eax=False):
        device = loopopen(None)
        if not device:
            raise RuntimeError('ALC_SOFT_loopback unavailable')
        # Centre routing needs a centre speaker: render 5.1 for it, stereo otherwise.
        layout = 0x1504 if routed else 0x1501  # ALC_5POINT1_SOFT / ALC_STEREO_SOFT
        attributes = (integer * 9)(0x1990, layout, 0x1991, 0x1406, 0x1007, 48000, 0x1992, 0, 0)
        context = create(device, attributes)
        if not context:
            close(device)
            raise RuntimeError('Float loopback context unavailable')
        current(context)
        objects = []
        try:
            def generate(kind):
                result = uint()
                fn('alGen' + kind, None, integer, C.POINTER(uint))(1, C.byref(result))
                objects.append((kind, result))
                return result.value
            buffer = generate('Buffers')
            source = generate('Sources')
            effect = generate('Effects')
            slot = generate('AuxiliaryEffectSlots')
            filter_ = generate('Filters')
            if routed:
                upload(buffer, enum(b'AL_FORMAT_51CHN16'), centre, C.sizeof(centre), 48000)
                source_i(source, enum(b'AL_DIRECT_CHANNELS_SOFT'), 1)
            else:
                upload(buffer, 0x1101, pcm, C.sizeof(pcm), 48000)  # mono 16-bit
            if eax:
                effect_i(effect, 0x8001, 0x8000)  # EAX reverb, as the engine prefers
                effect_f(effect, 0x0016, rolloff)  # AL_EAXREVERB_ROOM_ROLLOFF_FACTOR
            else:
                effect_i(effect, 0x8001, 1)  # standard EFX reverb
                effect_f(effect, 0x000C, rolloff)
            slot_i(slot, 1, effect)
            source_i(source, 0x1009, buffer)
            source_i(source, 0x1007, 1)
            source_i(source, 0x0202, 1)
            source_f(source, 0x1021, 0)  # engine owns the dry distance curve
            source_f(source, 0x1020, reference)
            source_3f(source, 0x1004, 0, 0, -distance)
            if wet:
                filter_i(filter_, 0x8001, 1)
                filter_f(filter_, 1, 0)
                source_i(source, 0x20005, filter_)
                if send_gain == 1.0:
                    source_3i(source, 0x20006, slot, 0, 0)
                else:
                    # The engine's send filter carries the rolloff it applies itself.
                    send = generate('Filters')
                    filter_i(send, 0x8001, 1)
                    filter_f(send, 1, send_gain)
                    source_3i(source, 0x20006, slot, 0, send)
            if error():
                raise RuntimeError('OpenAL rejected fixture settings')
            play(source)
            width = 6 if routed else 2
            mix = (floating * (48000 * width))()
            render(device, mix, 48000)
            if error():
                raise RuntimeError('OpenAL render failed')
            # Exclude the effect's initial rise; compare the same deterministic
            # noise and physical rendering at each distance, not API receipts.
            samples = list(mix)[24000 * width:]
            return math.sqrt(sum(value * value for value in samples) / len(samples))
        finally:
            # Context owns and destroys all objects, including queued sources.
            current(None)
            destroy(context)
            close(device)

    def length_fast(length):
        # idVec3::LengthFast, the distance ApplyWetDryRouting uses: one Newton step on
        # idMath::RSqrt's bit estimate, up to 0.18% short.
        square = length * length
        estimate, = struct.unpack('<f', struct.pack('<I', 0x5f3759df - (struct.unpack('<I', struct.pack('<f', square))[0] >> 1)))
        return square * estimate * (1.5 - estimate * estimate * square * 0.5)

    def engine_gain(distance, reference, rolloff):
        # SoundReverb_RoomRolloffGain (SoundReverbCore.h; its native test checks
        # the same values) for a centre-routed voice's send.
        return reference / (reference + rolloff * max(0.0, length_fast(distance) - reference))

    values = {
        'stock_reference_1': measure(1, 200, 0),
        'stock_reference_100': measure(100, 200, 0),
        'mod_near': measure(100, 100, 1),
        'mod_twice_min': measure(100, 200, 1),
        'mod_old_reference': measure(1, 200, 1),
        'mod_scaled_units': measure(1, 2, 1),
        'dry_reference_1': measure(1, 200, 1, False),
        'dry_reference_100': measure(100, 200, 1, False),
    }
    # Centre-routed positional sounds: OpenAL alone, then with the engine's send gain,
    # against the mono source's own attenuation, for standard and EAX reverb.
    for eax, tag in ((False, ''), (True, '_eax')):
        values['mono_near' + tag] = measure(100, 100, 1, eax=eax)
        values['centre_near' + tag] = measure(100, 100, 1, routed=True, eax=eax)
        for distance, rolloff in ((200, 1), (400, 1), (300, 2.5)):
            key = f'{distance}_{rolloff}{tag}'
            values['mono_' + key] = measure(100, distance, rolloff, eax=eax)
            values['centre_openal_' + key] = measure(100, distance, rolloff, routed=True, eax=eax)
            values['centre_engine_' + key] = measure(100, distance, rolloff, routed=True, eax=eax,
                                                     send_gain=engine_gain(distance, 100, rolloff))
        values['mono_near_r25' + tag] = measure(100, 100, 2.5, eax=eax)
        values['centre_near_r25' + tag] = measure(100, 100, 2.5, routed=True, eax=eax)
    values['centre_stock_near'] = measure(100, 100, 0, routed=True)
    values['centre_stock_far'] = measure(100, 400, 0, routed=True, send_gain=engine_gain(400, 100, 0))
    def close_ratio(a, b, expected):
        return values[b] > 1e-8 and abs(values[a] / values[b] - expected) < .005
    checks = {
        'stock_zero_unchanged': close_ratio('stock_reference_100', 'stock_reference_1', 1),
        'mod_half_gain_at_twice_min': close_ratio('mod_twice_min', 'mod_near', .5),
        'unit_scale_invariant': close_ratio('mod_twice_min', 'mod_scaled_units', 1),
        'old_default_reproduces_excess_loss': close_ratio('mod_old_reference', 'mod_twice_min', .01),
        'dry_mix_unchanged': close_ratio('dry_reference_100', 'dry_reference_1', 1),
        'centre_stock_zero_unchanged': close_ratio('centre_stock_far', 'centre_stock_near', 1),
    }
    for tag in ('', '_eax'):
        for distance, rolloff in ((200, 1), (400, 1), (300, 2.5)):
            key = f'{distance}_{rolloff}{tag}'
            near = '_r25' + tag if rolloff == 2.5 else tag
            mono = values['mono_' + key] / values['mono_near' + near]
            # The defect: OpenAL leaves a centre-routed send at full level at any distance.
            checks['openal_leaves_centre_send_' + key] = close_ratio('centre_openal_' + key, 'centre_near' + near, 1)
            # The engine's gain gives it the mono source's own attenuation.
            checks['centre_matches_mono_' + key] = close_ratio('centre_engine_' + key, 'centre_near' + near, mono) and \
                abs(mono - engine_gain(distance, 100, rolloff)) < .005
    return values, checks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--library', type=Path, default=ROOT / '.install' / ('OpenAL32.dll' if os.name == 'nt' else 'libopenal.so.1'))
    parser.add_argument('--require-provider', action='store_true', help='fail when the OpenAL library is missing')
    parser.add_argument('--output', type=Path, default=ROOT / '.tmp/audio/mod-reverb')
    args = parser.parse_args()
    checks = production_checks()
    values, provider = {}, None
    if args.library.is_file():
        library = args.library.resolve()
        values, rendered = loopback_checks(library)
        checks.update(rendered)
        provider = hashlib.sha256(library.read_bytes()).hexdigest()
    elif args.require_provider:
        checks['provider_present'] = False
    result = {'rms': values, 'checks': checks, 'passed': all(checks.values()), 'provider_sha256': provider,
              'physical_device': False,
              'renderer': 'ALC_SOFT_loopback stereo float 48000 Hz' if provider else f'skipped: no OpenAL library at {args.library}'}
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    (output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result, indent=2))
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
