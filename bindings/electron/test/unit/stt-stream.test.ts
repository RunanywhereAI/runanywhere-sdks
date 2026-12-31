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

test('a push stream transcribes every frame pushed before finish', async () => {
  let heard: number[] = [];
  const backend = {
    sttStateProto: async () =>
      STTServiceState.encode(STTServiceState.fromPartial({ isReady: true })).finish(),
    sttTranscribeStreamProto: async (
      bytes: Uint8Array,
      onEvent: (event: Uint8Array) => void
    ) => {
      const pcm = STTTranscriptionRequest.decode(bytes).audio?.audioData ?? new Uint8Array();
      heard = [...new Int16Array(pcm.slice().buffer)];
      const event = STTStreamEvent.fromPartial({
        kind: STTStreamEventKind.STT_STREAM_EVENT_KIND_FINAL,
        finalOutput: { text: 'hello' },
      });
      onEvent(STTStreamEvent.encode(event).finish());
    },
  };
  setAudioNativeForTests({
    audioPcm16ToFloat32: (samples: Int16Array) => Float32Array.from(samples),
    audioFloat32ToPcm16: (samples: Float32Array) => Int16Array.from(samples),
  } as unknown as AudioNative);

  try {
    const stt = createSttNamespace({
      backend,
      requireReady: () => undefined,
    } as unknown as SpeechDeps);
    const stream = await stt.openStream({ encoding: 'PCM_S16_LE', sampleRate: 16000 });
    for (const frame of [[1, 2], [3, 4], [5]]) {
      const samples = new Uint8Array(Int16Array.from(frame).buffer);
      stream.pushFrame({ samples, sampleCount: frame.length });
    }
    stream.finish();

    const types: string[] = [];
    for await (const event of stream.events) types.push(event.type);

    assert.deepEqual(heard, [1, 2, 3, 4, 5]);
    assert.deepEqual(types, ['started', 'transcriptFinal', 'completed']);
  } finally {
    setAudioNativeForTests(null);
  }
});
