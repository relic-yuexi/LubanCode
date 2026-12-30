import React, { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import {
  ArrowUp,
  ExternalLink,
  Maximize2,
  Mic,
  MicOff,
  Minimize2,
  Pin,
  Volume2,
  VolumeX,
  X,
} from 'lucide-react';
import { createStudioTransport } from '../transport';
import type { CompanionLoadedAvatarAsset, CompanionSnapshot } from '../types';
import { moodMeta } from '../lib/companion';
import { petReactionLine } from '../lib/avatar';
import {
  speakCompanionText,
  startSpeechRecognition,
  type RecognizerHandle,
  type SpeakHandle,
} from '../lib/voice';
import { CompanionAvatarStage } from './CompanionAvatarStage';

export function CompanionPetView() {
  const transport = useMemo(() => createStudioTransport(), []);
  const [snapshot, setSnapshot] = useState<CompanionSnapshot | null>(null);
  const [threadId, setThreadId] = useState('');
  const [bubbleText, setBubbleText] = useState('我在这里陪着你，随时都可以聊聊。');
  const [draft, setDraft] = useState('');
  const [busy, setBusy] = useState(false);
  const [compact, setCompact] = useState(false);
  const [alwaysOnTop, setAlwaysOnTop] = useState(true);
  const [speaking, setSpeaking] = useState(false);
  const [mouthLevel, setMouthLevel] = useState(0);
  const [listening, setListening] = useState(false);
  const [loadedAsset, setLoadedAsset] = useState<CompanionLoadedAvatarAsset | null>(null);
  const [connected, setConnected] = useState(false);

  const speakRef = useRef<SpeakHandle | null>(null);
  const recRef = useRef<RecognizerHandle | null>(null);
  const streamingBufRef = useRef<string>('');
  const threadIdRef = useRef<string>('');
  const snapshotRef = useRef<CompanionSnapshot | null>(null);
  threadIdRef.current = threadId;
  snapshotRef.current = snapshot;

  const stopSpeaking = useCallback(() => {
    speakRef.current?.stop();
    speakRef.current = null;
    setSpeaking(false);
    setMouthLevel(0);
  }, []);

  const speakText = useCallback(
    (text: string) => {
      const av = snapshotRef.current?.persona.avatar;
      if (!text.trim() || av?.voiceProvider === 'off') return;
      stopSpeaking();
      setSpeaking(true);
      speakRef.current = speakCompanionText({
        text,
        provider: av?.voiceProvider || 'browser',
        voiceId: av?.voiceId,
        model: av?.ttsModel,
        speed: av?.ttsSpeed,
        transport,
        onMouthLevel: (lvl) => setMouthLevel(lvl),
        onDone: () => {
          setSpeaking(false);
          setMouthLevel(0);
          speakRef.current = null;
        },
        onError: (msg) => setBubbleText(msg),
      });
    },
    [stopSpeaking, transport],
  );

  const syncCompanion = useCallback(async () => {
    try {
      const snap = await transport.rpc<CompanionSnapshot>('companion/get', {});
      setSnapshot(snap);
      if (snap.lifeState.innerThought) {
        setBubbleText(snap.lifeState.innerThought);
      }
      if (typeof snap.persona.avatar?.petAlwaysOnTop === 'boolean') {
        setAlwaysOnTop(snap.persona.avatar.petAlwaysOnTop);
      }
      const ensured = await transport
        .rpc<{ threadId?: string }>('companion/ensure_thread', {})
        .catch(() => null);
      if (ensured?.threadId) setThreadId(ensured.threadId);
    } catch {
      // daemon may not be connected yet
    }
  }, [transport]);

  useEffect(() => {
    const avatar = snapshot?.persona.avatar;
    if (
      !avatar ||
      (avatar.kind !== 'custom_2d' && avatar.kind !== 'live2d') ||
      !avatar.modelPath.trim() ||
      !transport.readLocalAvatarAsset
    ) {
      setLoadedAsset(null);
      return;
    }
    void transport
      .readLocalAvatarAsset(avatar.modelPath.trim())
      .then((asset) => setLoadedAsset(asset))
      .catch(() => setLoadedAsset(null));
  }, [snapshot?.persona.avatar?.kind, snapshot?.persona.avatar?.modelPath, transport]);

  useEffect(() => {
    const unsub = transport.onEvent((ev) => {
      if (ev.kind === 'daemon_status' && ev.status) {
        setConnected(ev.status.connected);
        return;
      }
      if (ev.kind === 'reconnected') {
        setConnected(true);
        void syncCompanion();
        return;
      }
      if (ev.kind !== 'rpc_event' || !ev.method) return;
      const p = (ev.params ?? {}) as Record<string, unknown>;
      if (ev.method === 'companion/state') {
        void transport
          .rpc<CompanionSnapshot>('companion/get', {})
          .then((s) => setSnapshot(s))
          .catch(() => undefined);
      } else if (ev.method === 'companion/proactive') {
        const msg = typeof p.message === 'string' ? p.message : '';
        if (msg) {
          setBubbleText(msg);
          if (snapshotRef.current?.persona.avatar?.autoSpeak) {
            speakText(msg);
          }
        }
      } else if (ev.method === 'turn/delta' && typeof p.threadId === 'string') {
        if (p.threadId === threadIdRef.current && typeof p.delta === 'string') {
          streamingBufRef.current += p.delta;
          setBubbleText(streamingBufRef.current.slice(-160));
        }
      } else if (ev.method === 'turn/completed' && typeof p.threadId === 'string') {
        if (p.threadId === threadIdRef.current) {
          setBusy(false);
          const finalText = streamingBufRef.current.trim();
          if (finalText && snapshotRef.current?.persona.avatar?.autoSpeak) {
            speakText(finalText);
          }
        }
      }
    });

    void transport
      .getStatus()
      .then((st) => {
        setConnected(st.connected);
        if (st.connected) void syncCompanion();
        else return transport.connect().then((st2) => {
          setConnected(st2.connected);
          if (st2.connected) void syncCompanion();
        });
        return undefined;
      })
      .catch(() => undefined);

    return () => {
      unsub();
      stopSpeaking();
      recRef.current?.stop();
    };
  }, [speakText, stopSpeaking, syncCompanion, transport]);

  const handleSend = async (e?: React.FormEvent) => {
    e?.preventDefault();
    const text = draft.trim();
    if (!text || !connected || busy) return;
    setDraft('');
    setBusy(true);
    streamingBufRef.current = '';
    setBubbleText('正在想怎么回复你…');
    try {
      let tid = threadIdRef.current;
      if (!tid) {
        const ensured = await transport.rpc<{ threadId?: string; workspaceDir?: string }>(
          'companion/ensure_thread',
          {},
        );
        if (ensured.threadId) {
          tid = ensured.threadId;
        } else {
          const started = await transport.rpc<{ threadId: string }>('thread/start', {
            cwd: ensured.workspaceDir || snapshotRef.current?.workspaceDir || '',
          });
          tid = started.threadId;
          await transport.rpc('companion/update', { threadId: tid }).catch(() => undefined);
        }
        setThreadId(tid);
      }
      await transport.rpc('turn/start', { threadId: tid, text });
    } catch (err) {
      setBusy(false);
      setBubbleText(err instanceof Error ? err.message : '发送失败');
    }
  };

  const toggleMic = () => {
    if (listening) {
      recRef.current?.stop();
      recRef.current = null;
      setListening(false);
      return;
    }
    const av = snapshot?.persona.avatar;
    setListening(true);
    recRef.current = startSpeechRecognition({
      provider: av?.asrProvider || 'browser',
      language: 'zh-CN',
      model: av?.asrModel,
      transport,
      onInterim: (t) => setDraft(t),
      onFinal: (t) => setDraft((cur) => (cur ? `${cur} ${t}` : t)),
      onError: (msg) => setBubbleText(msg),
      onEnd: () => {
        setListening(false);
        recRef.current = null;
      },
    });
  };

  const toggleCompact = async () => {
    const next = !compact;
    setCompact(next);
    await transport.setCompanionPetOptions?.({ compact: next }).catch(() => undefined);
  };

  const togglePin = async () => {
    const next = !alwaysOnTop;
    setAlwaysOnTop(next);
    await transport.setCompanionPetOptions?.({ alwaysOnTop: next }).catch(() => undefined);
  };

  const name = snapshot?.persona.name || '林汐';
  const mood = moodMeta(snapshot?.lifeState.mood);

  return (
    <div className={`pet-shell ${compact ? 'pet-compact' : ''}`}>
      <header className="pet-header" data-tauri-drag-region>
        <div className="pet-header-left" data-tauri-drag-region>
          <span className="pet-name">{name}</span>
          <span className={`companion-mood-pill ${mood.toneClass}`}>{mood.label}</span>
        </div>
        <div className="pet-header-actions">
          <button
            type="button"
            className={`icon-btn ${alwaysOnTop ? 'text-amber' : ''}`}
            onClick={() => void togglePin()}
            title={alwaysOnTop ? '取消置顶' : '窗口置顶'}
            aria-label="切换置顶"
          >
            <Pin size={12} />
          </button>
          <button
            type="button"
            className="icon-btn"
            onClick={() => void toggleCompact()}
            title={compact ? '展开气泡与输入框' : '收起为迷你桌宠'}
            aria-label="切换紧凑模式"
          >
            {compact ? <Maximize2 size={12} /> : <Minimize2 size={12} />}
          </button>
          <button
            type="button"
            className="icon-btn"
            onClick={() => void transport.focusMainCompanionWindow?.()}
            title="回到主窗口"
            aria-label="回到主窗口"
          >
            <ExternalLink size={12} />
          </button>
          <button
            type="button"
            className="icon-btn"
            onClick={() => void transport.closeCompanionPetWindow?.()}
            title="关闭桌宠"
            aria-label="关闭桌宠"
          >
            <X size={12} />
          </button>
        </div>
      </header>

      <div className="pet-stage-wrap">
        <CompanionAvatarStage
          name={name}
          kind={snapshot?.persona.avatar?.kind || '2d'}
          size="pet"
          mood={snapshot?.lifeState.mood}
          expressionTag={snapshot?.lifeState.expressionTag}
          pad={snapshot?.lifeState.pad}
          speaking={speaking}
          mouthLevel={mouthLevel}
          loadedAsset={loadedAsset}
          onPet={() => setBubbleText(petReactionLine(name, snapshot?.lifeState.mood))}
        />
      </div>

      {!compact && (
        <>
          <div className="pet-bubble">
            <span className="pet-bubble-text">{bubbleText}</span>
            <button
              type="button"
              className="icon-btn pet-bubble-tts"
              onClick={() => (speaking ? stopSpeaking() : speakText(bubbleText))}
              title={speaking ? '停止朗读' : '朗读'}
              aria-label={speaking ? '停止朗读' : '朗读'}
            >
              {speaking ? <VolumeX size={12} /> : <Volume2 size={12} />}
            </button>
          </div>
          <form className="pet-composer" onSubmit={(e) => void handleSend(e)}>
            <button
              type="button"
              className={`icon-btn ${listening ? 'companion-voice-active' : ''}`}
              onClick={toggleMic}
              title={listening ? '停止录音' : '语音输入'}
              aria-label="语音输入"
            >
              {listening ? <MicOff size={13} /> : <Mic size={13} />}
            </button>
            <input
              type="text"
              className="pet-input"
              value={draft}
              onChange={(e) => setDraft(e.target.value)}
              placeholder={connected ? `和 ${name} 说一句…` : '等待连接服务…'}
              disabled={!connected || busy}
            />
            <button
              type="submit"
              className="composer-send-btn pet-send-btn"
              disabled={!connected || busy || !draft.trim()}
              aria-label="发送"
            >
              <ArrowUp size={13} />
            </button>
          </form>
        </>
      )}
    </div>
  );
}
