import { describe, expect, it } from 'vitest';
import { parseInlineTokens, parseMarkdownBlocks, sanitizeHref } from './markdown';

describe('sanitizeHref', () => {
  it('allows http, https, and mailto URLs', () => {
    expect(sanitizeHref('https://example.com/path?a=1')).toBe('https://example.com/path?a=1');
    expect(sanitizeHref('http://127.0.0.1:8080/test')).toBe('http://127.0.0.1:8080/test');
    expect(sanitizeHref('mailto:dev@example.com')).toBe('mailto:dev@example.com');
  });

  it('rejects javascript:, data:, vbscript:, and control chars', () => {
    expect(sanitizeHref('javascript:alert(1)')).toBeNull();
    expect(sanitizeHref('JAVASCRIPT:void(0)')).toBeNull();
    expect(sanitizeHref('data:text/html,<script>alert(1)</script>')).toBeNull();
    expect(sanitizeHref('vbscript:msgbox(1)')).toBeNull();
    expect(sanitizeHref('https://example.com/\nfoo')).toBeNull();
  });
});

describe('parseMarkdownBlocks', () => {
  it('parses headings, fenced code blocks, lists, blockquotes, and tables', () => {
    const md = [
      '# Title One',
      '',
      'A paragraph with **bold**, *italic*, ~~strike~~, and `code`.',
      '',
      '```ts',
      'const x = 1;',
      '```',
      '',
      '> Quoted text',
      '',
      '- item one',
      '- [x] done task',
      '',
      '| A | B |',
      '| --- | --- |',
      '| 1 | 2 |',
    ].join('\n');

    const blocks = parseMarkdownBlocks(md);
    expect(blocks[0]).toMatchObject({ type: 'heading', level: 1 });
    expect(blocks[1]).toMatchObject({ type: 'paragraph' });
    expect(blocks[2]).toEqual({ type: 'code', language: 'ts', code: 'const x = 1;' });
    expect(blocks[3]).toMatchObject({ type: 'blockquote' });
    expect(blocks[4]).toMatchObject({ type: 'list', ordered: false });
    expect(blocks[5]).toMatchObject({ type: 'table' });
  });

  it('neutralizes <script> tags and unsafe links as plain text', () => {
    const md = '<script>alert("xss")</script> and [click](javascript:alert(1)) and [ok](https://luban.dev)';
    const tokens = parseInlineTokens(md);

    const scriptToken = tokens.find(
      (t) => t.type === 'text' && t.text.includes('<script>alert("xss")</script>'),
    );
    expect(scriptToken).toBeDefined();

    const links = tokens.filter((t) => t.type === 'link');
    expect(links).toHaveLength(1);
    expect(links[0]).toMatchObject({
      type: 'link',
      href: 'https://luban.dev/',
    });
  });

  it('does not treat snake_case identifiers as italics', () => {
    const tokens = parseInlineTokens('call foo_bar_baz now');
    expect(tokens).toEqual([{ type: 'text', text: 'call foo_bar_baz now' }]);
  });
});
