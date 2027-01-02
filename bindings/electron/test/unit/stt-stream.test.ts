// `finish()` comes right after the last frame, while the frames before it are
// still being converted. Every frame that was pushed has to reach the engine.
import assert from 'node:assert/strict';
import { test } from 'node:test';

import {
  STTServiceState,
  STTStreamEvent,
  STTStreamEventKind,
  STTTranscriptionRequest,
} from '@runanywhere/proto-ts/stt_options';

import { setAudioNativeForTests, type AudioNative } from '../../dist/audio';
import { createSttNamespace, type SpeechDeps } from '../../dist/api/speech';

/** Pushes 16-bit frames, finishes right away, and reports what the engine and the app got. */
async function transcribeFrames(
  frames: number[][],
  toFloat32: (samples: Int16Array) => Float32Array = (samples) => Float32Array.from(samples)
): Promise<{ passes: number[][]; types: string[] }> {
  const passes: number[][] = [];
  const backend = {
    sttStateProto: async () =>
      STTServiceState.encode(STTServiceState.fromPartial({ isReady: true })).finish(),
    sttTranscribeStreamProto: async (
      bytes: Uint8Array,
      onEvent: (event: Uint8Array) => void
    ) => {
      const pcm = STTTranscriptionRequest.decode(bytes).audio?.audioData ?? new Uint8Array();
      passes.push([...new Int16Array(pcm.slice().buffer)]);
      const event = STTStreamEvent.fromPartial({
        kind: STTStreamEventKind.STT_STREAM_EVENT_KIND_FINAL,
        finalOutput: { text: 'hello' },
      });
      onEvent(STTStreamEvent.encode(event).finish());
    },
  };
  setAudioNativeForTests({
    audioPcm16ToFloat32: toFloat32,
    audioFloat32ToPcm16: (samples: Float32Array) => Int16Array.from(samples),
  } as unknown as AudioNative);

  try {
    const stt = createSttNamespace({
      backend,
      requireReady: () => undefined,
    } as unknown as SpeechDeps);
    const stream = await stt.openStream({ encoding: 'PCM_S16_LE', sampleRate: 16000 });
    for (const frame of frames) {
      const samples = new Uint8Array(Int16Array.from(frame).buffer);
      stream.pushFrame({ samples, sampleCount: frame.length });
    }
    stream.finish();

    const types: string[] = [];
    for await (const event of stream.events) types.push(event.type);
    // An engine pass that nobody waits for would start after the last event.
    await new Promise((resolve) => setImmediate(resolve));
    return { passes, types };
  } finally {
    setAudioNativeForTests(null);
  }
}

test('a push stream transcribes every frame pushed before finish', async () => {
  const { passes, types } = await transcribeFrames([[1, 2], [3, 4], [5]]);

  assert.deepEqual(passes, [[1, 2, 3, 4, 5]]);
  assert.deepEqual(types, ['started', 'transcriptFinal', 'completed']);
});

test('a frame that cannot be converted ends the stream without an engine pass', async () => {
  const { passes, types } = await transcribeFrames([[1, 2], [3, 4], [5]], (samples) => {
    if (samples[0] === 3) throw new Error('bad frame');
    return Float32Array.from(samples);
  });

  assert.deepEqual(passes, []);
  assert.deepEqual(types, ['started', 'failed']);
});
