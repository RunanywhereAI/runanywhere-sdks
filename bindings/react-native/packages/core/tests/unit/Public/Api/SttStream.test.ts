/**
 * `stt.transcribeStream` hands the native session 16-bit samples, whichever
 * encoding the caller's audio is in. The session has no encoding field, so
 * float bytes passed on as they are would be read as noise.
 *
 * The session sends one final result per phrase and stays open until the audio
 * ends, so the stream goes on after a final result.
 */

const WAV_HEADER_SIZE = 44;

const mockNative = {
  audioFloat32ToWav: jest.fn<ArrayBuffer, [ArrayBuffer, number]>(),
};
const mockSessionChunks: Uint8Array[] = [];
let mockSessionResults: { text: string; isFinal: boolean }[] = [];

jest.mock('../../../../src/native', () => ({
  isNativeModuleAvailable: jest.fn(() => true),
  requireNativeModule: jest.fn(() => mockNative),
}));

jest.mock('../../../../src/Public/Api/Bridge', () => ({
  nextRequestId: jest.fn(() => 'stt-1'),
}));

jest.mock('../../../../src/Public/Extensions/STT/RunAnywhere+STT', () => ({
  sttState: jest.fn(),
  transcribeStream: async function* (chunks: AsyncIterable<Uint8Array>) {
    for await (const chunk of chunks) mockSessionChunks.push(chunk);
    yield* mockSessionResults;
  },
}));

import { AudioInputs } from '../../../../src/Public/Api/Inputs';
import { stt } from '../../../../src/Public/Api/Stt';
import type {
  AudioInput,
  TranscriptionEvent,
} from '../../../../src/Public/Api/Types';

async function transcribe(
  ...audio: AudioInput[]
): Promise<TranscriptionEvent[]> {
  async function* chunks(): AsyncIterable<AudioInput> {
    yield* audio;
  }
  const events: TranscriptionEvent[] = [];
  for await (const event of stt.transcribeStream(chunks())) events.push(event);
  return events;
}

describe('stt.transcribeStream', () => {
  beforeEach(() => {
    mockSessionChunks.length = 0;
    mockSessionResults = [{ text: 'done', isFinal: true }];
    mockNative.audioFloat32ToWav.mockReset();
  });

  test('converts float samples to 16-bit samples', async () => {
    const wav = new Uint8Array(WAV_HEADER_SIZE + 4);
    wav.set([1, 2, 3, 4], WAV_HEADER_SIZE);
    mockNative.audioFloat32ToWav.mockReturnValue(wav.buffer);
    const samples = new Float32Array([0.5, -0.5]);

    await transcribe(AudioInputs.float32(samples, 24000));

    const [bytes, sampleRate] = mockNative.audioFloat32ToWav.mock.calls[0]!;
    expect(new Float32Array(bytes)).toEqual(samples);
    expect(sampleRate).toBe(24000);
    expect(mockSessionChunks).toEqual([new Uint8Array([1, 2, 3, 4])]);
  });

  test('passes 16-bit samples on unchanged', async () => {
    const bytes = new Uint8Array([9, 8, 7, 6]);

    await transcribe(AudioInputs.pcm16(bytes));

    expect(mockNative.audioFloat32ToWav).not.toHaveBeenCalled();
    expect(mockSessionChunks).toEqual([bytes]);
  });

  test('goes on after a final result and completes with the session', async () => {
    mockSessionResults = [
      { text: 'one two', isFinal: true },
      { text: 'three', isFinal: false },
      { text: 'three four', isFinal: true },
    ];

    const events = await transcribe(AudioInputs.pcm16(new Uint8Array([1, 2])));

    expect(events.map((event) => event.type)).toEqual([
      'started',
      'transcriptFinal',
      'partial',
      'transcriptFinal',
      'completed',
    ]);
    const texts = events.flatMap((event) =>
      event.type === 'transcriptFinal' ? [event.segment.text] : []
    );
    expect(texts).toEqual(['one two', 'three four']);
  });
});
