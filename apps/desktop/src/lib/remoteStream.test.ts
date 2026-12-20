import { describe, expect, it } from 'vitest';
import {
  buildRemoteTurnStartRequest,
  createRemoteStreamState,
  ingestRemoteStreamBatch,
  mapRemoteRecordsToItems,
} from './remoteStream';

describe('remote stream dedupe and historyGap latching', () => {
  it('dedupes by uiSeq and sourceId, advances lastUiSeq monotonically, and latches historyGap true', () => {
    const s0 = createRemoteStreamState();
    const b1 = ingestRemoteStreamBatch(s0, {
      nodeId: 'node-1',
      sessionId: 'sess-1',
      uiStreamId: 'uis-a',
      historyGap: false,
      records: [
        { uiSeq: 1, recordType: 'assistant_text', payload: { text: 'hello' } },
        { uiSeq: 2, recordType: 'tool_result', payload: { toolCallId: 'tc1', resultId: 'r1', preview: 'ok' } },
      ],
    });
    expect(b1.added).toHaveLength(2);
    expect(b1.state.lastUiSeq).toBe(2);
    expect(b1.state.historyGap).toBe(false);

    // Duplicate + fallback sourceId + historyGap: true + outer uiSeq ignored
    const b2 = ingestRemoteStreamBatch(b1.state, {
      nodeId: 'node-1',
      sessionId: 'sess-1',
      uiStreamId: 'uis-a',
      uiSeq: 999,
      lastUiSeq: 1,
      historyGap: true,
      records: [
        { uiSeq: 2, recordType: 'tool_result', payload: { toolCallId: 'tc1', resultId: 'r1', preview: 'dup' } },
        { sourceId: 'src-x', recordType: 'assistant_text', payload: { text: 'from source' } },
        { sourceId: 'src-x', recordType: 'assistant_text', payload: { text: 'dup source' } },
      ],
    });
    expect(b2.added).toHaveLength(1);
    expect(b2.state.records).toHaveLength(3);
    expect(b2.state.lastUiSeq).toBe(2);
    expect(b2.state.historyGap).toBe(true);

    // Subsequent batch with historyGap: false must NOT clear sticky flag
    const b3 = ingestRemoteStreamBatch(b2.state, {
      nodeId: 'node-1',
      sessionId: 'sess-1',
      uiStreamId: 'uis-a',
      historyGap: false,
      lastUiSeq: 5,
      records: [],
    });
    expect(b3.state.historyGap).toBe(true);
    expect(b3.state.lastUiSeq).toBe(5);

    const mapped = mapRemoteRecordsToItems(
      b3.state.records,
      {},
      { 'node-1::sess-1::tc1::r1': 'FULL OUTPUT CONTENT' },
    );
    expect(mapped[1].fullResultLoaded).toBe(true);
    expect(mapped[1].fullResultText).toBe('FULL OUTPUT CONTENT');
  });

  it('builds remote/turn/start requests safely', () => {
    const req = buildRemoteTurnStartRequest({
      nodeId: ' gpu-1 ',
      prompt: ' run benchmark ',
      resultSyncMode: 'full',
      sessionId: 'rsess-1',
    });
    expect(req).toEqual({
      nodeId: 'gpu-1',
      prompt: 'run benchmark',
      autoOpen: true,
      resultSyncMode: 'full',
      sessionId: 'rsess-1',
    });
  });
});
