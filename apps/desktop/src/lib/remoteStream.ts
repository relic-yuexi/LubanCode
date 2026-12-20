import type { RemoteStreamRecord, RemoteStreamState, StreamItem } from '../types';

export function createRemoteStreamState(): RemoteStreamState {
  return {
    seenKeys: {},
    records: [],
    lastUiSeq: 0,
    uiStreamId: '',
    historyGap: false,
  };
}

export interface RemoteBatchIngestResult {
  state: RemoteStreamState;
  added: RemoteStreamRecord[];
}

export function ingestRemoteStreamBatch(
  state: RemoteStreamState | undefined | null,
  payload: Record<string, unknown> | undefined | null,
): RemoteBatchIngestResult {
  const prev = state ?? createRemoteStreamState();
  const nextSeen: Record<string, boolean> = { ...prev.seenKeys };
  const nextRecords: RemoteStreamRecord[] = prev.records.slice();
  let lastUiSeq =
    typeof prev.lastUiSeq === 'number' && Number.isFinite(prev.lastUiSeq) && prev.lastUiSeq >= 0
      ? Math.floor(prev.lastUiSeq)
      : 0;
  let uiStreamId = String(prev.uiStreamId || '');
  let historyGap = Boolean(prev.historyGap);

  const p = payload && typeof payload === 'object' ? payload : {};
  const batchNodeId = String(p.nodeId ?? p.node_id ?? '');
  const batchSessionId = String(p.sessionId ?? p.session_id ?? '');
  const batchStreamId = String(p.uiStreamId ?? p.ui_stream_id ?? '');
  if (batchStreamId) {
    uiStreamId = batchStreamId;
  }
  if (p.historyGap === true || p.history_gap === true) {
    historyGap = true;
  }

  const added: RemoteStreamRecord[] = [];
  const rawRecords = Array.isArray(p.records) ? p.records : [];
  for (const raw of rawRecords) {
    if (!raw || typeof raw !== 'object' || Array.isArray(raw)) continue;
    const rec = raw as Record<string, unknown>;

    const recNodeId = String(rec.nodeId ?? rec.node_id ?? batchNodeId ?? '');
    const recSessionId = String(rec.sessionId ?? rec.session_id ?? batchSessionId ?? '');
    const recStreamId = String(rec.uiStreamId ?? rec.ui_stream_id ?? batchStreamId ?? uiStreamId ?? '');
    if (recStreamId && !uiStreamId) {
      uiStreamId = recStreamId;
    }

    const rawSeq = rec.uiSeq !== undefined ? rec.uiSeq : rec.ui_seq;
    const hasNumericSeq = typeof rawSeq === 'number' && Number.isFinite(rawSeq) && rawSeq >= 0;
    const recSeq = hasNumericSeq ? Math.floor(rawSeq) : 0;
    const sourceId = String(rec.sourceId ?? rec.source_id ?? '').trim();

    const dedupeKey = hasNumericSeq
      ? `${recNodeId}|${recSessionId}|${recStreamId}|${recSeq}`
      : sourceId
        ? `${recNodeId}|${recSessionId}|${recStreamId}|source:${sourceId}`
        : `${recNodeId}|${recSessionId}|${recStreamId}|0`;

    const kind = String(rec.kind ?? rec.recordType ?? rec.record_type ?? rec.type ?? '');
    const rawPayload = rec.payload;
    const normalizedPayload: Record<string, unknown> =
      rawPayload && typeof rawPayload === 'object' && !Array.isArray(rawPayload)
        ? (rawPayload as Record<string, unknown>)
        : rawPayload !== undefined
          ? { value: rawPayload }
          : {};

    if (!nextSeen[dedupeKey]) {
      nextSeen[dedupeKey] = true;
      const normalized: RemoteStreamRecord = {
        nodeId: recNodeId,
        sessionId: recSessionId,
        uiStreamId: recStreamId,
        uiSeq: recSeq,
        sourceId,
        kind,
        payload: normalizedPayload,
        policyVersion: String(rec.policyVersion ?? rec.policy_version ?? ''),
        recordSha256: String(rec.recordSha256 ?? rec.record_sha256 ?? ''),
      };
      nextRecords.push(normalized);
      added.push(normalized);
    }

    if (recSeq > lastUiSeq) {
      lastUiSeq = recSeq;
    }
  }

  // Advance only from batch-level lastUiSeq, never outer global uiSeq
  const batchLastSeq = p.lastUiSeq !== undefined ? p.lastUiSeq : p.last_ui_seq;
  if (typeof batchLastSeq === 'number' && Number.isFinite(batchLastSeq) && batchLastSeq > lastUiSeq) {
    lastUiSeq = Math.floor(batchLastSeq);
  }

  return {
    state: {
      seenKeys: nextSeen,
      records: nextRecords,
      lastUiSeq,
      uiStreamId,
      historyGap,
    },
    added,
  };
}

export interface RemoteTurnStartRequest {
  nodeId: string;
  prompt: string;
  autoOpen: boolean;
  resultSyncMode: 'preview' | 'full';
  sessionId?: string;
  projectId?: string;
  clientOperationId?: string;
}

export function buildRemoteTurnStartRequest(opts: {
  nodeId: string;
  prompt: string;
  sessionId?: string;
  projectId?: string;
  autoOpen?: boolean;
  resultSyncMode?: 'preview' | 'full';
  clientOperationId?: string;
}): RemoteTurnStartRequest {
  const nodeId = opts.nodeId.trim();
  const prompt = opts.prompt.trim();
  if (!nodeId) throw new Error('remote/turn/start requires non-empty nodeId');
  if (!prompt) throw new Error('remote/turn/start requires non-empty prompt');

  const req: RemoteTurnStartRequest = {
    nodeId,
    prompt,
    autoOpen: opts.autoOpen !== false,
    resultSyncMode: opts.resultSyncMode === 'full' ? 'full' : 'preview',
  };
  if (opts.sessionId?.trim()) req.sessionId = opts.sessionId.trim();
  if (opts.projectId?.trim()) req.projectId = opts.projectId.trim();
  if (opts.clientOperationId?.trim()) req.clientOperationId = opts.clientOperationId.trim();
  return req;
}

export function remoteStreamKey(nodeId: string, sessionId: string): string {
  return `${nodeId}::${sessionId}`;
}

export function mapRemoteRecordsToItems(
  records: RemoteStreamRecord[],
  readyResults: Record<string, boolean>,
  fullResults: Record<string, string> = {},
): StreamItem[] {
  const items: StreamItem[] = [];
  for (const rec of records) {
    const p = rec.payload;
    const textVal =
      typeof p.text === 'string'
        ? p.text
        : typeof p.delta === 'string'
          ? p.delta
          : typeof p.summary === 'string'
            ? p.summary
            : typeof p.message === 'string'
              ? p.message
              : typeof p.preview === 'string'
                ? p.preview
                : typeof p.value === 'string'
                  ? p.value
                  : '';

    const kindLower = rec.kind.toLowerCase();
    const id = `rrec-${rec.uiStreamId || 's'}-${rec.uiSeq || rec.sourceId || items.length}`;

    if (kindLower.includes('user') || kindLower === 'prompt') {
      items.push({
        id,
        kind: 'user',
        role: 'user',
        text: textVal || JSON.stringify(p),
        status: 'succeeded',
        nodeId: rec.nodeId,
        sessionId: rec.sessionId,
      });
    } else if (kindLower.includes('thinking')) {
      items.push({
        id,
        kind: 'thinking',
        text: textVal || JSON.stringify(p),
        status: 'succeeded',
        nodeId: rec.nodeId,
        sessionId: rec.sessionId,
      });
    } else if (kindLower.includes('tool') || kindLower.includes('command') || kindLower.includes('result')) {
      const toolCallId = String(p.toolCallId ?? p.tool_call_id ?? p.callId ?? '');
      const resultId = String(p.resultId ?? p.result_id ?? '');
      const readyKey = `${rec.nodeId}::${rec.sessionId}::${toolCallId}::${resultId}`;
      const loadedFull = fullResults[readyKey];
      const isErr = p.isError === true || p.is_error === true || p.status === 'failed';
      items.push({
        id,
        kind: kindLower.includes('command') ? 'command' : 'tool',
        toolName: String(p.toolName ?? p.tool ?? p.name ?? rec.kind ?? 'remote_tool'),
        toolCallId,
        resultId,
        nodeId: rec.nodeId,
        sessionId: rec.sessionId,
        text: textVal,
        resultText:
          typeof p.resultPreview === 'string'
            ? p.resultPreview
            : typeof p.preview === 'string'
              ? p.preview
              : typeof p.result === 'string'
                ? p.result
                : textVal,
        fullResultText: loadedFull,
        fullResultLoaded: loadedFull !== undefined,
        resultAvailable: Boolean(resultId && toolCallId) || Boolean(readyResults[readyKey]),
        isError: isErr,
        exitCode: typeof p.exitCode === 'number' ? p.exitCode : null,
        status: isErr
          ? 'failed'
          : p.status === 'running'
            ? 'running'
            : p.status === 'cancelled'
              ? 'cancelled'
              : 'succeeded',
      });
    } else if (kindLower.includes('assistant') || kindLower.includes('text') || kindLower.includes('delta') || kindLower.includes('output')) {
      // Merge consecutive streaming deltas from the same turn/stream if possible
      const prev = items[items.length - 1];
      if (prev && prev.kind === 'assistant' && kindLower.includes('delta')) {
        prev.text += textVal;
        continue;
      }
      items.push({
        id,
        kind: 'assistant',
        role: 'assistant',
        text: textVal || JSON.stringify(p),
        status: 'succeeded',
        nodeId: rec.nodeId,
        sessionId: rec.sessionId,
      });
    } else {
      items.push({
        id,
        kind: 'notice',
        text: `[${rec.kind || 'event'}] ${textVal || JSON.stringify(p)}`,
        status: 'succeeded',
        nodeId: rec.nodeId,
        sessionId: rec.sessionId,
      });
    }
  }
  return items;
}
