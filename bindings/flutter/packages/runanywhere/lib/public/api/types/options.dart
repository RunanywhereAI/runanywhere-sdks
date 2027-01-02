// SPDX-License-Identifier: Apache-2.0
//
// Public options types for the v3 API surface. Every default resolves from the
// generated `*Convenience.defaults()` factories, which are derived from the
// `rac_default` annotations in idl/*.proto — no literal is copied by hand.

import 'package:fixnum/fixnum.dart' show Int64;
import 'package:runanywhere/generated/convenience/ra_convenience.dart';
import 'package:runanywhere/generated/diarization.pb.dart' as diar_pb;
import 'package:runanywhere/generated/diffusion_options.pb.dart' as diff_pb;
import 'package:runanywhere/generated/embeddings_options.pb.dart' as embed_pb;
import 'package:runanywhere/generated/embeddings_options.pbenum.dart'
    show EmbeddingsPoolingStrategy;
import 'package:runanywhere/generated/llm_options.pb.dart'
    show LLMGenerationOptions;
import 'package:runanywhere/generated/model_types.pbenum.dart'
    show AudioFormat, InferenceFramework;
// Prefixed because the public API declares its own AudioEncoding.
import 'package:runanywhere/generated/model_types.pbenum.dart' as model_pb;
import 'package:runanywhere/generated/rag.pb.dart' show RAGConfiguration;
import 'package:runanywhere/generated/segmentation.pb.dart' as seg_pb;
import 'package:runanywhere/generated/structured_output.pb.dart'
    show StructuredOutputOptions;
import 'package:runanywhere/generated/structured_output.pbenum.dart'
    as so_pb;
import 'package:runanywhere/generated/stt_options.pb.dart' show STTOptions;
import 'package:runanywhere/generated/thinking_tag_pattern.pb.dart'
    as think_pb;
import 'package:runanywhere/generated/thinking_tag_pattern.pbenum.dart'
    show ReasoningMode;
import 'package:runanywhere/generated/tool_calling.pb.dart'
    show ToolCallingOptions, ToolDefinition;
import 'package:runanywhere/generated/tool_calling.pbenum.dart'
    show ToolChoiceMode;
import 'package:runanywhere/generated/tts_options.pb.dart' show TTSOptions;

import 'package:runanywhere/generated/vad_options.pb.dart' show VADOptions;
import 'package:runanywhere/generated/vlm_options.pb.dart'
    show VLMGenerationRequest, VLMImage;
import 'package:runanywhere/public/api/types/inputs.dart';

export 'package:runanywhere/generated/embeddings_options.pbenum.dart'
    show EmbeddingsPoolingStrategy;
export 'package:runanywhere/generated/model_types.pbenum.dart'
    show AudioFormat, InferenceFramework, ModelCategory;
export 'package:runanywhere/generated/thinking_tag_pattern.pbenum.dart'
    show ReasoningMode;


LLMGenerationOptions? _llmDefaults;
STTOptions? _sttDefaults;
TTSOptions? _ttsDefaults;
VADOptions? _vadDefaults;
embed_pb.EmbeddingsOptions? _embedDefaults;
RAGConfiguration? _ragDefaults;
diff_pb.DiffusionGenerationOptions? _imageDefaults;
diar_pb.DiarizationOptions? _diarizationDefaults;
ToolCallingOptions? _toolDefaults;

LLMGenerationOptions get _llm =>
    _llmDefaults ??= LLMGenerationOptionsConvenience.defaults();
STTOptions get _stt => _sttDefaults ??= STTOptionsConvenience.defaults();
TTSOptions get _tts => _ttsDefaults ??= TTSOptionsConvenience.defaults();
VADOptions get _vad => _vadDefaults ??= VADOptionsConvenience.defaults();
embed_pb.EmbeddingsOptions get _embed =>
    _embedDefaults ??= EmbeddingsOptionsConvenience.defaults();
RAGConfiguration get _rag =>
    _ragDefaults ??= RAGConfigurationConvenience.defaults();
diff_pb.DiffusionGenerationOptions get _image =>
    _imageDefaults ??= DiffusionGenerationOptionsConvenience.defaults();
diar_pb.DiarizationOptions get _diarization =>
    _diarizationDefaults ??= DiarizationOptionsConvenience.defaults();
ToolCallingOptions get _tools =>
    _toolDefaults ??= ToolCallingOptions(maxToolCalls: 5);

/// Thinking-phase control for a generation request.
class ReasoningOptions {
  /// Configure whether the model thinks and whether thoughts reach the caller.
  const ReasoningOptions({
    this.mode = ReasoningMode.REASONING_MODE_ON,
    this.includeInOutput = false,
    this.pattern,
  });

  /// Whether the thinking phase runs at all.
  final ReasoningMode mode;

  /// True streams thought tokens to the caller instead of stripping them.
  final bool includeInOutput;

  /// Opening thinking tag for models whose markers differ from the catalog
  /// default; the closing tag is derived from it. Null uses the model's own.
  final String? pattern;

  /// Build the generated reasoning options.
  think_pb.ReasoningOptions toProto() {
    final proto = think_pb.ReasoningOptions(
      mode: mode,
      includeInOutput: includeInOutput,
    );
    final open = pattern;
    if (open != null && open.isNotEmpty) {
      proto.pattern = think_pb.ThinkingTagPattern(
        openTag: open,
        closeTag: open.startsWith('<')
            ? '</${open.substring(1)}'
            : '/$open',
      );
    }
    return proto;
  }
}

/// How the model may use registered tools during a generation.
class ToolChoice {
  const ToolChoice._(this.mode, this.forcedName);

  /// Let the model decide whether to call a tool.
  static const ToolChoice auto = ToolChoice._(
    ToolChoiceMode.TOOL_CHOICE_MODE_AUTO,
    null,
  );

  /// Forbid tool calls for this generation.
  static const ToolChoice none = ToolChoice._(
    ToolChoiceMode.TOOL_CHOICE_MODE_NONE,
    null,
  );

  /// Require at least one tool call.
  static const ToolChoice required = ToolChoice._(
    ToolChoiceMode.TOOL_CHOICE_MODE_REQUIRED,
    null,
  );

  /// Require a call to exactly this tool.
  factory ToolChoice.forced(String name) =>
      ToolChoice._(ToolChoiceMode.TOOL_CHOICE_MODE_SPECIFIC, name);

  /// Generated choice policy.
  final ToolChoiceMode mode;

  /// Tool name pinned by [ToolChoice.forced].
  final String? forcedName;
}

/// Schema constraint applied to a generation's output.
class StructuredOutput {
  /// Constrain output to [schema].
  const StructuredOutput({
    required this.schema,
    this.mode = StructuredOutputMode.constrained,
    this.strict = true,
    this.includeSchemaInPrompt = true,
  });

  /// JSON Schema the output must satisfy, as raw JSON Schema text.
  ///
  /// idl/structured_output.proto deleted the typed `JSONSchema` message tree
  /// outright: `StructuredOutputOptions.schema` is now a plain JSON Schema
  /// string (one arm of a `oneof constraint { schema | grammar | regex }`).
  /// commons' `rac_structured_output_schema_to_json_proto` (the former
  /// proto-tree-to-text serializer) is a permanently-retired stub now, so
  /// callers must already hold the schema as text.
  final String schema;

  /// How the schema constraint is enforced during generation.
  final StructuredOutputMode mode;

  /// True rejects output that does not validate instead of repairing it.
  ///
  /// `StructuredOutputOptions.strict_mode` was deleted outright — this knob
  /// has no wire home anymore. Kept on the public struct for API stability
  /// but currently has no effect on the built proto.
  final bool strict;

  /// Include schema instructions in the prompt. Defaults to true.
  final bool includeSchemaInPrompt;

  /// Build the generated structured-output options.
  StructuredOutputOptions toProto() {
    final proto = StructuredOutputOptions(
      schema: schema,
      includeSchemaInPrompt: includeSchemaInPrompt,
    );
    switch (mode) {
      case StructuredOutputMode.constrained:
        proto.mode = so_pb.StructuredOutputMode.STRUCTURED_OUTPUT_MODE_CONSTRAINED;
        break;
      case StructuredOutputMode.validationOnly:
        proto.mode = so_pb.StructuredOutputMode.STRUCTURED_OUTPUT_MODE_VALIDATION_ONLY;
        break;
      case StructuredOutputMode.repair:
        proto.mode = so_pb.StructuredOutputMode.STRUCTURED_OUTPUT_MODE_REPAIR;
        break;
    }
    return proto;
  }
}

/// Sampling, prompting, reasoning, and tool controls for `llm` and `vlm`.
class LlmOptions {
  /// Override any subset of the generation defaults.
  LlmOptions({
    this.model,
    int? maxOutputTokens,
    double? temperature,
    double? topP,
    this.topK,
    this.minP,
    this.frequencyPenalty,
    this.presencePenalty,
    double? repetitionPenalty,
    this.seed,
    this.stopSequences = const <String>[],
    this.systemPrompt,
    this.reasoning,
    this.structuredOutput,
    this.tools = const <ToolDefinition>[],
    this.toolChoice = ToolChoice.auto,
    int? maxToolCalls,
    this.autoExecute = true,
  }) : _argMaxOutputTokens = maxOutputTokens,
       _argTemperature = temperature,
       _argTopP = topP,
       _argRepetitionPenalty = repetitionPenalty,
       _argMaxToolCalls = maxToolCalls;

  final int? _argMaxOutputTokens;
  final double? _argTemperature;
  final double? _argTopP;
  final double? _argRepetitionPenalty;
  final int? _argMaxToolCalls;

  /// Model slug to generate with. Absent auto-loads, downloading if needed.
  final String? model;

  /// Hard cap on generated tokens.
  int get maxOutputTokens => _argMaxOutputTokens ?? _llm.maxOutputTokens;

  /// Sampling temperature. 0 is greedy decoding.
  double get temperature => _argTemperature ?? _llm.temperature;

  /// Nucleus-sampling mass.
  double get topP => _argTopP ?? _llm.topP;

  /// Top-k truncation. Null disables it.
  final int? topK;

  /// Minimum-probability truncation. Null disables it.
  final double? minP;

  /// OpenAI-style frequency penalty.
  final double? frequencyPenalty;

  /// OpenAI-style presence penalty.
  final double? presencePenalty;

  /// Repetition penalty. 1.0 is no penalty.
  double get repetitionPenalty => _argRepetitionPenalty ?? _llm.repeatPenalty;

  /// Deterministic sampling seed.
  final int? seed;

  /// Strings that halt generation when emitted.
  final List<String> stopSequences;

  /// System instruction prepended to the conversation.
  final String? systemPrompt;

  /// Thinking-phase control.
  final ReasoningOptions? reasoning;

  /// Output schema constraint.
  final StructuredOutput? structuredOutput;

  /// Tools offered for this generation. Empty uses the registry.
  final List<ToolDefinition> tools;

  /// How the model may use those tools.
  final ToolChoice toolChoice;

  /// Maximum tool-call round trips before the loop stops.
  int get maxToolCalls => _argMaxToolCalls ?? _tools.maxToolCalls;

  /// Whether the SDK runs a requested tool call itself and feeds the result
  /// back into the loop. False returns the parsed call to the caller instead
  /// of invoking it — the same contract as the direct tool-calling API's
  /// `autoExecute`, reachable from `generate`/`generateStream` with inline
  /// tools. Mirrors Kotlin `LlmOptions.autoExecute`.
  final bool autoExecute;

  /// Build the generated LLM generation options.
  LLMGenerationOptions toProto({List<ToolDefinition> registeredTools = const <ToolDefinition>[]}) {
    final proto = LLMGenerationOptions(
      maxOutputTokens: maxOutputTokens,
      temperature: temperature,
      topP: topP,
      // idl/llm_options.proto renamed repetition_penalty -> repeat_penalty
      // (industry name: llama.cpp / Ollama both spell it repeat_penalty).
      repeatPenalty: repetitionPenalty,
      stopSequences: stopSequences,
    );
    if (topK != null) proto.topK = topK!;
    if (minP != null) proto.minP = minP!;
    if (frequencyPenalty != null) proto.frequencyPenalty = frequencyPenalty!;
    if (presencePenalty != null) proto.presencePenalty = presencePenalty!;
    if (seed != null) proto.seed = Int64(seed!);
    if (systemPrompt != null) proto.systemPrompt = systemPrompt!;
    final reasoningOptions = reasoning;
    if (reasoningOptions != null) {
      proto.reasoning = reasoningOptions.toProto();
    }
    final schema = structuredOutput;
    if (schema != null) {
      proto.structuredOutput = schema.toProto();
    }
    final effectiveTools = tools.isNotEmpty ? tools : registeredTools;
    if (effectiveTools.isNotEmpty ||
        toolChoice.mode != ToolChoiceMode.TOOL_CHOICE_MODE_AUTO) {
      final calling = ToolCallingOptions(
        tools: effectiveTools,
        toolChoice: toolChoice.mode,
        maxToolCalls: maxToolCalls,
        autoExecute: autoExecute,
      );
      final forced = toolChoice.forcedName;
      if (forced != null) {
        calling.forcedToolName = forced;
      }
      proto.toolCalling = calling;
    }
    return proto;
  }

  /// Create a copy with modified fields.
  LlmOptions copyWith({
    String? model,
    int? maxOutputTokens,
    double? temperature,
    double? topP,
    int? topK,
    double? minP,
    double? frequencyPenalty,
    double? presencePenalty,
    double? repetitionPenalty,
    int? seed,
    List<String>? stopSequences,
    String? systemPrompt,
    ReasoningOptions? reasoning,
    StructuredOutput? structuredOutput,
    List<ToolDefinition>? tools,
    ToolChoice? toolChoice,
    int? maxToolCalls,
    bool? autoExecute,
  }) => LlmOptions(
    model: model ?? this.model,
    maxOutputTokens: maxOutputTokens ?? _argMaxOutputTokens,
    temperature: temperature ?? _argTemperature,
    topP: topP ?? _argTopP,
    topK: topK ?? this.topK,
    minP: minP ?? this.minP,
    frequencyPenalty: frequencyPenalty ?? this.frequencyPenalty,
    presencePenalty: presencePenalty ?? this.presencePenalty,
    repetitionPenalty: repetitionPenalty ?? _argRepetitionPenalty,
    seed: seed ?? this.seed,
    stopSequences: stopSequences ?? this.stopSequences,
    systemPrompt: systemPrompt ?? this.systemPrompt,
    reasoning: reasoning ?? this.reasoning,
    structuredOutput: structuredOutput ?? this.structuredOutput,
    tools: tools ?? this.tools,
    toolChoice: toolChoice ?? this.toolChoice,
    maxToolCalls: maxToolCalls ?? _argMaxToolCalls,
    autoExecute: autoExecute ?? this.autoExecute,
  );

  /// Build the generated VLM request envelope for [prompt] over [images].
  ///
  /// `VLMGenerationOptions` was deleted outright (idl/vlm_options.proto):
  /// its 11 sampling fields were name-for-name copies of
  /// `LLMGenerationOptions` with drifted defaults, so VLM now shares the
  /// exact same [toProto] options this class already builds for `llm`.
  /// `vision` carries the four genuinely vision-specific knobs; neither has
  /// a public [LlmOptions] knob yet, so it stays default. Mirrors Swift
  /// `LlmOptions.toVLMRequest(prompt:images:)`.
  VLMGenerationRequest toVlmRequest({
    required String prompt,
    required List<VLMImage> images,
    List<ToolDefinition> registeredTools = const <ToolDefinition>[],
  }) => VLMGenerationRequest(
    prompt: prompt,
    images: images,
    options: toProto(registeredTools: registeredTools),
  );
}

/// Language, formatting, and speaker controls for `stt`.
class SttOptions {
  /// Override any subset of the transcription defaults.
  ///
  /// [translateToEnglish] has no wire home: idl/stt_options.proto's
  /// `STTOptions` carries no such field (only `diarize`, `speakersExpected`,
  /// `silenceDurationMs`, `language`, `enablePunctuation`,
  /// `enableWordTimestamps`). Kept on the public constructor for API
  /// stability but currently has no effect on the built proto.
  SttOptions({
    this.language,
    bool? punctuation,
    bool? wordTimestamps,
    this.diarization = false,
    this.maxSpeakers,
    this.translateToEnglish = false,
  }) : _argPunctuation = punctuation,
       _argWordTimestamps = wordTimestamps;

  final bool? _argPunctuation;
  final bool? _argWordTimestamps;

  /// BCP-47 language tag. Null auto-detects.
  final String? language;

  /// True restores punctuation and casing.
  bool get punctuation => _argPunctuation ?? _stt.enablePunctuation;

  /// True attaches per-word timings.
  bool get wordTimestamps => _argWordTimestamps ?? _stt.enableWordTimestamps;

  /// True labels each word with a speaker.
  final bool diarization;

  /// Upper bound on distinct speakers. Null lets the model decide.
  final int? maxSpeakers;

  /// True translates non-English speech into English text. Currently
  /// inert — see the constructor doc.
  final bool translateToEnglish;

  /// Build the generated STT options.
  STTOptions toProto() {
    final proto = STTOptions(
      enablePunctuation: punctuation,
      enableWordTimestamps: wordTimestamps,
      diarize: diarization,
    );
    final tag = language;
    if (tag != null) proto.language = tag;
    if (maxSpeakers != null) proto.speakersExpected = maxSpeakers!;
    return proto;
  }
}

/// Voice, prosody, and output-format controls for `tts`.
class TtsOptions {
  /// Override any subset of the synthesis defaults.
  TtsOptions({
    this.voice,
    String? language,
    double? speed,
    double? pitch,
    AudioFormat? format,
    int? sampleRate,
  }) : _argLanguage = language,
       _argSpeed = speed,
       _argPitch = pitch,
       _argFormat = format,
       _argSampleRate = sampleRate;

  final String? _argLanguage;
  final double? _argSpeed;
  final double? _argPitch;
  final AudioFormat? _argFormat;
  final int? _argSampleRate;

  /// Voice id inside the loaded model. Null uses the engine default.
  final String? voice;

  /// BCP-47 language tag for the synthesized speech.
  String get language => _argLanguage ?? _tts.languageCode;

  /// Playback rate multiplier.
  double get speed => _argSpeed ?? _tts.speed;

  /// Pitch multiplier.
  double get pitch => _argPitch ?? _tts.pitch;

  /// Encoding of the returned audio.
  AudioFormat get format => _argFormat ?? _tts.audioFormat;

  /// Sample rate of the returned audio.
  int get sampleRate => _argSampleRate ?? _tts.sampleRate;

  /// Build the generated TTS options.
  TTSOptions toProto() {
    final proto = TTSOptions(
      languageCode: language,
      speed: speed,
      pitch: pitch,
      volume: _tts.volume,
      audioFormat: format,
      sampleRate: sampleRate,
    );
    final voiceId = voice;
    if (voiceId != null) proto.voice = voiceId;
    return proto;
  }
}

/// Sensitivity and timing controls for `vad`.
class VadOptions {
  /// Override any subset of the detection defaults.
  VadOptions({
    this.activationThreshold,
    int? minSpeechMs,
    int? minSilenceMs,
    int? prefixPaddingMs,
  }) : _argMinSpeechMs = minSpeechMs,
       _argMinSilenceMs = minSilenceMs,
       _argPrefixPaddingMs = prefixPaddingMs;

  final int? _argMinSpeechMs;
  final int? _argMinSilenceMs;
  final int? _argPrefixPaddingMs;

  /// Speech-probability cutoff. Null uses the model's calibrated default.
  final double? activationThreshold;

  /// Shortest run of speech that opens a segment.
  int get minSpeechMs => _argMinSpeechMs ?? _vad.minSpeechDurationMs;

  /// Shortest run of silence that closes a segment.
  int get minSilenceMs => _argMinSilenceMs ?? _vad.minSilenceDurationMs;

  /// Audio retained ahead of a segment so onsets are not clipped.
  int get prefixPaddingMs => _argPrefixPaddingMs ?? _vad.prefixPaddingMs;

  /// Build the generated VAD options.
  VADOptions toProto() {
    final proto = VADOptions(
      minSpeechDurationMs: minSpeechMs,
      minSilenceDurationMs: minSilenceMs,
      prefixPaddingMs: prefixPaddingMs,
    );
    if (activationThreshold != null) {
      proto.activationThreshold = activationThreshold!;
    }
    return proto;
  }
}

/// Normalization and pooling controls for `embeddings`.
class EmbedOptions {
  /// Override any subset of the embedding defaults.
  EmbedOptions({
    bool? normalize,
    EmbeddingsPoolingStrategy? pooling,
  }) : _argNormalize = normalize,
       _argPooling = pooling;

  final bool? _argNormalize;
  final EmbeddingsPoolingStrategy? _argPooling;

  /// True L2-normalizes each vector after pooling.
  bool get normalize => _argNormalize ?? true;

  /// How token vectors collapse into one sentence vector.
  EmbeddingsPoolingStrategy get pooling =>
      _argPooling ?? EmbeddingsPoolingStrategy.EMBEDDINGS_POOLING_STRATEGY_MEAN;

  /// Build the generated embeddings options.
  embed_pb.EmbeddingsOptions toProto() => embed_pb.EmbeddingsOptions(
    normalize: normalize,
    pooling: pooling,
    nThreads: _embed.nThreads,
  );
}

/// Whether `images.generate` synthesizes from scratch or repaints a region.
///
/// `DiffusionMode` (the wire enum) was deleted outright
/// (idl/diffusion_options.proto): "Mode is inferred, never declared: no
/// image = text-to-image, image = image-to-image, image + mask_image =
/// inpainting." This class keeps the same public shape and lets [toProto]
/// infer the wire mode from whether [input]/[mask] are present.
class ImageMode {
  const ImageMode._(this.input, this.mask);

  /// Synthesize a new image from the prompt alone.
  static const ImageMode generate = ImageMode._(null, null);

  /// Repaint the masked region of [input].
  factory ImageMode.inpaint(ImageInput input, ImageInput mask) =>
      ImageMode._(input, mask);

  /// Base image for inpainting.
  final ImageInput? input;

  /// Mask marking the region to repaint.
  final ImageInput? mask;
}

/// Size, sampling, and progress controls for `images`.
class ImageOptions {
  /// Override any subset of the image-generation defaults.
  ImageOptions({
    this.negativePrompt,
    this.width,
    this.height,
    int? steps,
    double? guidanceScale,
    this.seed,
    this.mode = ImageMode.generate,
    this.reportPartials = false,
  }) : _argSteps = steps,
       _argGuidanceScale = guidanceScale;

  final int? _argSteps;
  final double? _argGuidanceScale;

  /// Concepts to steer away from.
  final String? negativePrompt;

  /// Output width in pixels. Null uses the model's native size.
  final int? width;

  /// Output height in pixels. Null uses the model's native size.
  final int? height;

  /// Denoising steps.
  int get steps => _argSteps ?? _image.steps;

  /// Classifier-free guidance strength.
  double get guidanceScale => _argGuidanceScale ?? _image.guidanceScale;

  /// Deterministic sampling seed.
  final int? seed;

  /// Generate-from-scratch or inpaint.
  final ImageMode mode;

  /// True emits intermediate images through `images.generateStream`.
  final bool reportPartials;

  /// Build the generated diffusion options for [prompt].
  ///
  /// `DiffusionMode`/`report_intermediate_images`/`denoise_strength`/
  /// `input_image*` were all deleted or renamed (idl/diffusion_options.proto):
  /// mode is inferred from whether `image`/`mask_image` are set rather than
  /// declared by an enum; the base image field is `image`/`image_media_type`
  /// (no separate width/height — the bytes are an encoded PNG/JPEG
  /// container, not raw pixels); denoise strength is `strength`; and
  /// intermediate-image reporting has no request-side opt-in anymore
  /// ([reportPartials] only gates whether [namespaces/media.dart] emits the
  /// `INTERMEDIATE_IMAGE` stream events it already receives).
  diff_pb.DiffusionGenerationOptions toProto(String prompt) {
    final proto = diff_pb.DiffusionGenerationOptions(
      prompt: prompt,
      steps: steps,
      guidanceScale: guidanceScale,
      strength: _image.strength,
    );
    if (negativePrompt != null) proto.negativePrompt = negativePrompt!;
    if (width != null) proto.width = width!;
    if (height != null) proto.height = height!;
    if (seed != null) proto.seed = Int64(seed!);
    final input = mode.input;
    if (input != null) {
      proto
        ..image = input.bytes
        ..imageMediaType = input.mediaType;
    }
    final mask = mode.mask;
    if (mask != null) {
      proto
        ..maskImage = mask.bytes
        ..maskImageMediaType = mask.mediaType;
    }
    return proto;
  }
}

/// Clustering controls for `diarization`.
class DiarizationOptions {
  /// Override any subset of the diarization defaults.
  DiarizationOptions({
    this.threshold,
    this.minimumDurationMs,
    this.mergeGapMs,
  });

  /// Speaker-change sensitivity. Null uses the model default.
  final double? threshold;

  /// Segments shorter than this are dropped.
  final int? minimumDurationMs;

  /// Adjacent same-speaker segments closer than this are merged.
  final int? mergeGapMs;

  /// Build the generated diarization options for [audio].
  diar_pb.DiarizationOptions toProto(AudioInput audio) {
    final defaults = _diarization;
    final proto = diar_pb.DiarizationOptions(
      sampleRate: audio.format.sampleRate > 0
          ? audio.format.sampleRate
          : defaults.sampleRate,
      channels: audio.format.channels,
      encoding: audio.format.encoding == AudioEncoding.pcm16
          ? model_pb.AudioEncoding.AUDIO_ENCODING_PCM_S16_LE
          : model_pb.AudioEncoding.AUDIO_ENCODING_PCM_F32_LE,
      threshold: threshold ?? defaults.threshold,
    );
    if (minimumDurationMs != null) {
      proto.minimumDurationMs = Int64(minimumDurationMs!);
    }
    if (mergeGapMs != null) {
      proto.mergeGapMs = Int64(mergeGapMs!);
    }
    return proto;
  }
}

/// Diagnostic controls for `segmentation`.
class SegmentationOptions {
  /// Ask for the human-viewable class-colour overlay alongside the mask.
  const SegmentationOptions({
    this.includeDiagnosticImage = false,
    this.includeConfidence = false,
  });

  /// True also returns a deterministic class-colour RGBA image.
  final bool includeDiagnosticImage;

  /// True also returns the chosen class probability for each source pixel.
  final bool includeConfidence;

  /// Build the generated segmentation options.
  seg_pb.SegmentationOptions toProto() => seg_pb.SegmentationOptions(
    includeDiagnosticRgba: includeDiagnosticImage,
    includeConfidence: includeConfidence,
  );
}

/// Silence window that ends a user turn in a voice session.
class Endpointing {
  /// Bound how long the session waits for more speech.
  const Endpointing({this.minDelayMs = 500, this.maxDelayMs = 3000});

  /// Silence required before the turn may close.
  final int minDelayMs;

  /// Silence after which the turn closes regardless.
  final int maxDelayMs;
}

/// Barge-in policy for a voice session.
class Interruption {
  /// Allow or forbid the user cutting the agent off.
  const Interruption({this.enabled = true, this.minDurationMs = 500});

  /// True lets user speech stop the agent mid-utterance.
  final bool enabled;

  /// Speech this long counts as an interruption rather than a cough.
  final int minDurationMs;
}

/// Turn-taking behaviour of a voice session.
class TurnHandlingOptions {
  /// Configure endpointing and barge-in.
  const TurnHandlingOptions({
    this.endpointing = const Endpointing(),
    this.interruption = const Interruption(),
  });

  /// When a user turn ends.
  final Endpointing endpointing;

  /// Whether the user may interrupt the agent.
  final Interruption interruption;
}

/// Chunking, retrieval, and persistence controls for a RAG session.
class RagConfig {
  /// Override any subset of the RAG defaults.
  RagConfig({
    int? topK,
    int? chunkSize,
    int? chunkOverlap,
    this.similarityThreshold,
    this.persistPath,
  }) : _argTopK = topK,
       _argChunkSize = chunkSize,
       _argChunkOverlap = chunkOverlap;

  final int? _argTopK;
  final int? _argChunkSize;
  final int? _argChunkOverlap;

  /// Chunks retrieved per query.
  int get topK => _argTopK ?? _rag.topK;

  /// Characters per indexed chunk.
  int get chunkSize => _argChunkSize ?? _rag.chunkSize;

  /// Characters shared between adjacent chunks.
  int get chunkOverlap => _argChunkOverlap ?? _rag.chunkOverlap;

  /// Minimum similarity a chunk needs to be returned.
  final double? similarityThreshold;

  /// Directory the index persists to.
  ///
  /// `RAGConfiguration.index_path`/`persist_index` were deleted outright
  /// (idl/rag.proto) — RAG is in-memory only now, with no on-disk index.
  /// Kept on the public constructor for API stability but currently has no
  /// effect on the built proto.
  final String? persistPath;

  /// Build the generated RAG configuration for the given models.
  RAGConfiguration toProto({
    required String embeddingModelId,
    String? llmModelId,
  }) {
    final proto = RAGConfiguration(
      embeddingModelId: embeddingModelId,
      topK: topK,
      chunkSize: chunkSize,
      chunkOverlap: chunkOverlap,
    );
    if (llmModelId != null) proto.llmModelId = llmModelId;
    if (similarityThreshold != null) {
      // idl/rag.proto renamed similarity_threshold -> score_threshold.
      proto.scoreThreshold = similarityThreshold!;
    }
    return proto;
  }
}

/// Hardware class [LoadOptions.accelerator] requests.
enum AcceleratorPolicy {
  /// Let the platform choose.
  auto,

  /// Force CPU execution.
  cpu,

  /// Force GPU execution.
  gpu,

  /// Force NPU execution.
  npu,
}

/// One ranked backend choice for [LoadOptions.backendPreferences].
class BackendPreference {
  /// Build a backend preference.
  const BackendPreference(this.backend, {this.required = false});

  /// Engine this preference names.
  final InferenceFramework backend;

  /// True fails the load instead of falling back past this entry.
  final bool required;
}

/// Placement knobs applied when a model is loaded.
class LoadOptions {
  /// Pin an engine or override runtime sizing for one load.
  const LoadOptions({
    this.backendPreferences = const <BackendPreference>[],
    this.accelerator,
    this.contextLength,
    this.threads,
    this.forceReload = false,
    // Deprecated aliases; kept as thin adapters for one release.
    this.framework,
    this.useGpu,
  });

  /// Ranked backend choices; the first entry the platform can honor wins.
  final List<BackendPreference> backendPreferences;

  /// Hardware class to run on.
  final AcceleratorPolicy? accelerator;

  /// Context window in tokens.
  final int? contextLength;

  /// CPU threads the engine may use.
  final int? threads;

  /// Reload even when the model is already resident.
  final bool forceReload;

  /// Deprecated: use [backendPreferences]. Engine to load with.
  final InferenceFramework? framework;

  /// Deprecated: use [accelerator]. True forces GPU offload, false forbids
  /// it, null lets the engine decide.
  final bool? useGpu;

  /// [backendPreferences], folding in the deprecated [framework] alias.
  List<BackendPreference> get resolvedBackendPreferences =>
      backendPreferences.isNotEmpty
      ? backendPreferences
      : (framework != null
            ? <BackendPreference>[BackendPreference(framework!)]
            : const <BackendPreference>[]);

  /// [accelerator], folding in the deprecated [useGpu] alias.
  AcceleratorPolicy? get resolvedAccelerator =>
      accelerator ??
      (useGpu != null
          ? (useGpu! ? AcceleratorPolicy.gpu : AcceleratorPolicy.cpu)
          : null);
}

/// Enforcement level `llm.generateStructured` applies to its schema.
enum StructuredOutputMode {
  /// Engine-constrained decoding (GBNF grammar sampling, enforced by the llama.cpp engine only; other backends generate unconstrained).
  constrained,

  /// Generate freely, then validate against the schema.
  validationOnly,

  /// Validate, then retry once with a repair instruction when invalid.
  repair,
}

/// Vector store backing RAG retrieval. Only the in-process store is available on-device.
enum RagVectorStore {
  /// In-process HNSW index.
  usearch,
}

/// Per-query retrieval overrides for `RagSession.query`/`queryStream`.
class RagRetrievalOptions {
  /// Override the session's retrieval defaults for one query.
  const RagRetrievalOptions({
    this.topK,
    this.similarityThreshold,
    this.bm25K1,
    this.bm25B,
    this.rrfK,
    this.vectorStore,
  });

  /// Chunks retrieved for this query. Null uses the session default.
  final int? topK;

  /// Minimum similarity a chunk needs to be returned this query.
  final double? similarityThreshold;

  /// BM25 term-frequency saturation; finite and `> 0` (0 is rejected). Null uses the session default.
  final double? bm25K1;

  /// BM25 document-length normalization in `0..1`. Null uses the session default.
  final double? bm25B;

  /// Reciprocal-rank-fusion constant, `> 0` (0 is rejected). Null uses the session default.
  final int? rrfK;

  /// Vector store for this query. Null uses the session default.
  final RagVectorStore? vectorStore;
}

/// Per-query knobs for `RagSession.query`/`queryStream`.
class RagQueryOptions {
  /// Override retrieval and/or generation for one query.
  const RagQueryOptions({this.retrieval, this.generation});

  /// Retrieval overrides for this query.
  final RagRetrievalOptions? retrieval;

  /// Generation knobs for this query's answer.
  final LlmOptions? generation;
}
