import { describe, expect, it } from 'vitest';
import { clampSpeechSpeed, stripMarkdownForSpeech } from './voice';

describe('voice helpers', () => {
  it('strips markdown formatting cleanly before TTS playback', () => {
    const raw = [
      '# 标题',
      '',
      '这是**加粗**和`inline`以及[链接](https://example.com)。',
      '',
      '```ts',
      'const x = 1;',
      '```',
      '',
      '- 第一项',
      '> 一句引用',
    ].join('\n');
    const clean = stripMarkdownForSpeech(raw);
    expect(clean).toContain('标题');
    expect(clean).toContain('加粗');
    expect(clean).toContain('inline');
    expect(clean).toContain('链接');
    expect(clean).not.toContain('```');
    expect(clean).not.toContain('https://example.com');
    expect(clean).toContain('代码已省略');
  });

  it('clamps TTS playback speed within [0.5, 2.0]', () => {
    expect(clampSpeechSpeed(undefined)).toBe(1.0);
    expect(clampSpeechSpeed(0.1)).toBe(0.5);
    expect(clampSpeechSpeed(1.25)).toBe(1.25);
    expect(clampSpeechSpeed(4.0)).toBe(2.0);
  });
});
