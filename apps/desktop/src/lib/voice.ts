import type { StudioTransport } from '../transport/types';

export interface SpeakHandle {
  stop: () => void;
}

export interface SpeakOptions {
  text: string;
  provider: 'browser' | 'openai' | 'off' | string;
  voiceId?: string;
  model?: string;
  speed?: number;
  transport?: StudioTransport;
  onMouthLevel?: (level: number) => void;
  onDone?: () => void;
  onError?: (message: string) => void;
}

export interface RecognizerHandle {
  stop: () => void;
}

export interface RecognizerOptions {
  provider: 'browser' | 'openai' | 'off' | string;
  language?: string;
  model?: string;
  transport?: StudioTransport;
  onInterim?: (text: string) => void;
  onFinal: (text: string) => void;
  onError?: (message: string) => void;
  onEnd?: () => void;
}

export function stripMarkdownForSpeech(markdown: string): string {
  return markdown
    .replace(/```[\s\S]*?```/g, ' 代码已省略。 ')
    .replace(/`([^`]+)`/g, '$1')
    .replace(/!\[[^\]]*\]\([^)]*\)/g, '')
    .replace(/\[([^\]]+)\]\([^)]*\)/g, '$1')
    .replace(/^#{1,6}\s+/gm, '')
    .replace(/^>\s?/gm, '')
    .replace(/^\s*[-*+]\s+/gm, '')
    .replace(/^\s*\d+\.\s+/gm, '')
    .replace(/[*_~]+/g, '')
    .replace(/\s+/g, ' ')
    .trim();
}

export function clampSpeechSpeed(speed: number | undefined): number {
  if (typeof speed !== 'number' || !Number.isFinite(speed)) return 1.0;
  return Math.max(0.5, Math.min(2.0, speed));
}

export function isBrowserSpeechSynthesisSupported(): boolean {
  return typeof window !== 'undefined' && 'speechSynthesis' in window;
}

interface SpeechRecognitionAlternativeLike {
  transcript: string;
}

interface SpeechRecognitionResultLike {
  isFinal: boolean;
  0: SpeechRecognitionAlternativeLike;
}

interface SpeechRecognitionEventLike {
  resultIndex: number;
  results: ArrayLike<SpeechRecognitionResultLike>;
}

interface SpeechRecognitionLike {
  lang: string;
  interimResults: boolean;
  continuous: boolean;
  onresult: ((ev: SpeechRecognitionEventLike) => void) | null;
  onerror: ((ev: { error?: string }) => void) | null;
  onend: (() => void) | null;
  start: () => void;
  stop: () => void;
}

function getSpeechRecognitionCtor(): (new () => SpeechRecognitionLike) | null {
  if (typeof window === 'undefined') return null;
  const w = window as unknown as {
    SpeechRecognition?: new () => SpeechRecognitionLike;
    webkitSpeechRecognition?: new () => SpeechRecognitionLike;
  };
  return w.SpeechRecognition || w.webkitSpeechRecognition || null;
}

export function isBrowserAsrSupported(): boolean {
  return getSpeechRecognitionCtor() !== null;
}

function arrayBufferToBase64(buf: ArrayBuffer): string {
  const bytes = new Uint8Array(buf);
  let binary = '';
  const chunk = 0x8000;
  for (let i = 0; i < bytes.length; i += chunk) {
    binary += String.fromCharCode(...bytes.subarray(i, i + chunk));
  }
  return btoa(binary);
}

function base64ToBlobUrl(b64: string, mimeType: string): string {
  const bin = atob(b64);
  const bytes = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) {
    bytes[i] = bin.charCodeAt(i);
  }
  const blob = new Blob([bytes], { type: mimeType || 'audio/mpeg' });
  return URL.createObjectURL(blob);
}

function speakWithBrowser(
  cleanText: string,
  opts: SpeakOptions,
): SpeakHandle {
  if (!isBrowserSpeechSynthesisSupported()) {
    opts.onError?.('当前环境不支持浏览器语音合成');
    opts.onDone?.();
    return { stop: () => undefined };
  }
  let stopped = false;
  let timer: number | null = null;
  const synth = window.speechSynthesis;
  try {
    synth.cancel();
  } catch {
    // ignore
  }
  const utter = new SpeechSynthesisUtterance(cleanText);
  utter.lang = 'zh-CN';
  utter.rate = clampSpeechSpeed(opts.speed);

  const voices = synth.getVoices?.() || [];
  if (opts.voiceId) {
    const exact = voices.find((v) => v.name === opts.voiceId || v.voiceURI === opts.voiceId);
    if (exact) utter.voice = exact;
  } else {
    const zh = voices.find((v) => v.lang.toLowerCase().startsWith('zh'));
    if (zh) utter.voice = zh;
  }

  let phase = 0;
  let finished = false;
  let safetyTimer: number | null = null;
  const clearCadence = () => {
    if (timer !== null) {
      window.clearInterval(timer);
      timer = null;
    }
    if (safetyTimer !== null) {
      window.clearTimeout(safetyTimer);
      safetyTimer = null;
    }
    opts.onMouthLevel?.(0);
  };
  const finishOnce = () => {
    if (finished) return;
    finished = true;
    clearCadence();
    if (!stopped) opts.onDone?.();
  };

  const maxMs = Math.min(60000, Math.max(8000, cleanText.length * 450));
  safetyTimer = window.setTimeout(() => {
    finishOnce();
  }, maxMs);

  utter.onstart = () => {
    if (stopped || finished) return;
    timer = window.setInterval(() => {
      phase += 0.55;
      const lvl = 0.28 + Math.abs(Math.sin(phase)) * 0.62;
      opts.onMouthLevel?.(lvl);
    }, 85);
  };
  utter.onend = () => {
    finishOnce();
  };
  utter.onerror = (ev) => {
    const errCode = (ev as { error?: string } | undefined)?.error;
    if (!stopped && errCode && errCode !== 'canceled' && errCode !== 'interrupted') {
      opts.onError?.(`浏览器语音朗读失败 (${errCode})`);
    }
    finishOnce();
  };
  synth.speak(utter);

  return {
    stop: () => {
      stopped = true;
      finished = true;
      clearCadence();
      try {
        synth.cancel();
      } catch {
        // ignore
      }
      opts.onDone?.();
    },
  };
}

export function speakCompanionText(opts: SpeakOptions): SpeakHandle {
  const cleanText = stripMarkdownForSpeech(opts.text);
  if (!cleanText || opts.provider === 'off') {
    opts.onDone?.();
    return { stop: () => undefined };
  }

  if (opts.provider === 'openai' && opts.transport) {
    let stopped = false;
    let audio: HTMLAudioElement | null = null;
    let blobUrl: string | null = null;
    let rafId = 0;
    let audioCtx: AudioContext | null = null;

    const cleanup = () => {
      if (rafId) cancelAnimationFrame(rafId);
      rafId = 0;
      if (audio) {
        audio.pause();
        audio.src = '';
        audio = null;
      }
      if (blobUrl) {
        URL.revokeObjectURL(blobUrl);
        blobUrl = null;
      }
      if (audioCtx) {
        void audioCtx.close().catch(() => undefined);
        audioCtx = null;
      }
      opts.onMouthLevel?.(0);
    };

    void opts.transport
      .rpc<{ mimeType?: string; audioBase64?: string }>('companion/voice/speak', {
        text: cleanText,
        voiceId: opts.voiceId || undefined,
        model: opts.model || undefined,
        speed: clampSpeechSpeed(opts.speed),
      })
      .then((res) => {
        if (stopped) return;
        if (!res.audioBase64) throw new Error('empty TTS audio');
        blobUrl = base64ToBlobUrl(res.audioBase64, res.mimeType || 'audio/mpeg');
        audio = new Audio(blobUrl);
        try {
          const AudioCtx =
            window.AudioContext ||
            (window as unknown as { webkitAudioContext?: typeof AudioContext }).webkitAudioContext;
          if (AudioCtx) {
            audioCtx = new AudioCtx();
            const analyser = audioCtx.createAnalyser();
            analyser.fftSize = 256;
            const src = audioCtx.createMediaElementSource(audio);
            src.connect(analyser);
            analyser.connect(audioCtx.destination);
            const bins = new Uint8Array(analyser.frequencyBinCount);
            const pump = () => {
              if (stopped || !audio) return;
              analyser.getByteFrequencyData(bins);
              let sum = 0;
              for (let i = 0; i < bins.length; i++) sum += bins[i];
              const avg = sum / Math.max(1, bins.length);
              opts.onMouthLevel?.(Math.min(1, avg / 95));
              rafId = requestAnimationFrame(pump);
            };
            rafId = requestAnimationFrame(pump);
          }
        } catch {
          // Web Audio analyser optional; play audio directly
        }
        audio.onended = () => {
          cleanup();
          if (!stopped) opts.onDone?.();
        };
        audio.onerror = () => {
          cleanup();
          if (!stopped) {
            opts.onError?.('TTS 音频播放失败');
            opts.onDone?.();
          }
        };
        void audio.play().catch((err) => {
          cleanup();
          if (!stopped) {
            opts.onError?.(err instanceof Error ? err.message : '音频播放受阻');
            opts.onDone?.();
          }
        });
      })
      .catch((err) => {
        if (stopped) return;
        opts.onError?.(
          `OpenAI TTS 失败（已回退浏览器语音）: ${err instanceof Error ? err.message : String(err)}`,
        );
        const fb = speakWithBrowser(cleanText, opts);
        if (stopped) fb.stop();
      });

    return {
      stop: () => {
        stopped = true;
        cleanup();
        if (isBrowserSpeechSynthesisSupported()) {
          try {
            window.speechSynthesis.cancel();
          } catch {
            // ignore
          }
        }
        opts.onDone?.();
      },
    };
  }

  return speakWithBrowser(cleanText, opts);
}

export function startSpeechRecognition(opts: RecognizerOptions): RecognizerHandle {
  if (opts.provider === 'off') {
    opts.onEnd?.();
    return { stop: () => undefined };
  }

  if (opts.provider === 'openai' && opts.transport) {
    let recorder: MediaRecorder | null = null;
    let stream: MediaStream | null = null;
    let stopped = false;
    const chunks: BlobPart[] = [];

    const releaseStream = () => {
      if (stream) {
        for (const t of stream.getTracks()) t.stop();
        stream = null;
      }
    };

    if (!navigator?.mediaDevices?.getUserMedia || typeof MediaRecorder === 'undefined') {
      opts.onError?.('当前环境不支持麦克风录音');
      opts.onEnd?.();
      return { stop: () => undefined };
    }

    void navigator.mediaDevices
      .getUserMedia({ audio: true })
      .then((ms) => {
        if (stopped) {
          for (const t of ms.getTracks()) t.stop();
          return;
        }
        stream = ms;
        const mimeType = MediaRecorder.isTypeSupported('audio/webm')
          ? 'audio/webm'
          : MediaRecorder.isTypeSupported('audio/mp4')
            ? 'audio/mp4'
            : '';
        recorder = mimeType ? new MediaRecorder(ms, { mimeType }) : new MediaRecorder(ms);
        recorder.ondataavailable = (ev) => {
          if (ev.data.size > 0) chunks.push(ev.data);
        };
        recorder.onstop = () => {
          releaseStream();
          const finalMime = recorder?.mimeType || mimeType || 'audio/webm';
          const blob = new Blob(chunks, { type: finalMime });
          if (blob.size === 0) {
            opts.onEnd?.();
            return;
          }
          void blob
            .arrayBuffer()
            .then((buf) =>
              opts.transport!.rpc<{ text?: string }>('companion/voice/transcribe', {
                audioBase64: arrayBufferToBase64(buf),
                mimeType: finalMime,
                model: opts.model || undefined,
                language: opts.language || 'zh',
              }),
            )
            .then((res) => {
              const text = (res.text || '').trim();
              if (text) opts.onFinal(text);
            })
            .catch((err) => {
              opts.onError?.(`语音转写失败: ${err instanceof Error ? err.message : String(err)}`);
            })
            .finally(() => {
              opts.onEnd?.();
            });
        };
        recorder.start();
        opts.onInterim?.('正在录音…再次点击麦克风结束');
      })
      .catch((err) => {
        releaseStream();
        opts.onError?.(`无法访问麦克风: ${err instanceof Error ? err.message : String(err)}`);
        opts.onEnd?.();
      });

    return {
      stop: () => {
        stopped = true;
        if (recorder && recorder.state !== 'inactive') {
          recorder.stop();
        } else {
          releaseStream();
          opts.onEnd?.();
        }
      },
    };
  }

  const Ctor = getSpeechRecognitionCtor();
  if (!Ctor) {
    opts.onError?.('当前环境不支持浏览器语音识别，可在灵魂设置切换为 OpenAI 兼容 ASR');
    opts.onEnd?.();
    return { stop: () => undefined };
  }

  const rec = new Ctor();
  rec.lang = opts.language || 'zh-CN';
  rec.interimResults = true;
  rec.continuous = false;
  let finalBuf = '';

  rec.onresult = (ev) => {
    let interim = '';
    for (let i = ev.resultIndex; i < ev.results.length; i++) {
      const r = ev.results[i];
      const text = r[0]?.transcript || '';
      if (r.isFinal) {
        finalBuf += text;
      } else {
        interim += text;
      }
    }
    if (interim) opts.onInterim?.(interim);
    if (finalBuf.trim()) {
      opts.onFinal(finalBuf.trim());
      finalBuf = '';
    }
  };
  rec.onerror = (ev) => {
    if (ev.error && ev.error !== 'no-speech' && ev.error !== 'aborted') {
      opts.onError?.(`语音识别提示: ${ev.error}`);
    }
  };
  rec.onend = () => {
    opts.onEnd?.();
  };
  try {
    rec.start();
  } catch (err) {
    opts.onError?.(err instanceof Error ? err.message : '无法启动语音识别');
    opts.onEnd?.();
  }

  return {
    stop: () => {
      try {
        rec.stop();
      } catch {
        // ignore
      }
    },
  };
}
