export type InlineToken =
  | { type: 'text'; text: string }
  | { type: 'code'; text: string }
  | { type: 'bold'; children: InlineToken[] }
  | { type: 'italic'; children: InlineToken[] }
  | { type: 'strike'; children: InlineToken[] }
  | { type: 'link'; label: InlineToken[]; href: string };

export interface ListItemNode {
  checked?: boolean;
  children: InlineToken[];
}

export type MarkdownBlock =
  | { type: 'heading'; level: 1 | 2 | 3 | 4 | 5 | 6; children: InlineToken[] }
  | { type: 'code'; language: string; code: string }
  | { type: 'blockquote'; blocks: MarkdownBlock[] }
  | { type: 'list'; ordered: boolean; items: ListItemNode[] }
  | { type: 'hr' }
  | { type: 'table'; headers: InlineToken[][]; rows: InlineToken[][][] }
  | { type: 'paragraph'; children: InlineToken[] };

const SAFE_URL_PROTOCOLS = new Set(['http:', 'https:', 'mailto:']);

export function sanitizeHref(raw: string): string | null {
  const trimmed = raw.trim();
  if (!trimmed) return null;
  // Reject control chars or embedded whitespace smuggling
  for (let i = 0; i < trimmed.length; i++) {
    const code = trimmed.charCodeAt(i);
    if (code <= 0x1f || code === 0x7f) return null;
  }
  const lower = trimmed.toLowerCase();
  if (
    !lower.startsWith('http://') &&
    !lower.startsWith('https://') &&
    !lower.startsWith('mailto:')
  ) {
    return null;
  }
  try {
    const parsed = new URL(trimmed);
    if (!SAFE_URL_PROTOCOLS.has(parsed.protocol)) return null;
    if (parsed.protocol === 'mailto:') {
      return parsed.href;
    }
    if (!parsed.hostname) return null;
    return parsed.href;
  } catch {
    return null;
  }
}

function pushText(tokens: InlineToken[], text: string): void {
  if (!text) return;
  const last = tokens[tokens.length - 1];
  if (last && last.type === 'text') {
    last.text += text;
  } else {
    tokens.push({ type: 'text', text });
  }
}

export function parseInlineTokens(input: string, depth = 0): InlineToken[] {
  const tokens: InlineToken[] = [];
  if (!input) return tokens;
  if (depth > 8) {
    return [{ type: 'text', text: input }];
  }

  let i = 0;
  while (i < input.length) {
    const ch = input[i];

    // Inline code span `...`
    if (ch === '`') {
      let tickCount = 0;
      while (i + tickCount < input.length && input[i + tickCount] === '`') {
        tickCount++;
      }
      const fence = '`'.repeat(tickCount);
      const endIdx = input.indexOf(fence, i + tickCount);
      if (endIdx !== -1) {
        const codeContent = input.slice(i + tickCount, endIdx);
        tokens.push({ type: 'code', text: codeContent });
        i = endIdx + tickCount;
        continue;
      }
      pushText(tokens, fence);
      i += tickCount;
      continue;
    }

    // Markdown link [label](url)
    if (ch === '[') {
      const closeBracket = input.indexOf(']', i + 1);
      if (closeBracket !== -1 && input[closeBracket + 1] === '(') {
        const closeParen = findMatchingParen(input, closeBracket + 1);
        if (closeParen !== -1) {
          const rawLabel = input.slice(i + 1, closeBracket);
          const rawUrl = input.slice(closeBracket + 2, closeParen);
          const safeUrl = sanitizeHref(rawUrl);
          if (safeUrl) {
            tokens.push({
              type: 'link',
              label: parseInlineTokens(rawLabel, depth + 1),
              href: safeUrl,
            });
          } else {
            // Neutralize unsafe link schemes as plain text without losing label
            pushText(tokens, rawLabel || input.slice(i, closeParen + 1));
          }
          i = closeParen + 1;
          continue;
        }
      }
    }

    // Bold **...** or __...__
    if ((ch === '*' && input[i + 1] === '*') || (ch === '_' && input[i + 1] === '_')) {
      const marker = input.slice(i, i + 2);
      const endIdx = input.indexOf(marker, i + 2);
      if (endIdx !== -1 && endIdx > i + 2) {
        tokens.push({
          type: 'bold',
          children: parseInlineTokens(input.slice(i + 2, endIdx), depth + 1),
        });
        i = endIdx + 2;
        continue;
      }
    }

    // Strikethrough ~~...~~
    if (ch === '~' && input[i + 1] === '~') {
      const endIdx = input.indexOf('~~', i + 2);
      if (endIdx !== -1 && endIdx > i + 2) {
        tokens.push({
          type: 'strike',
          children: parseInlineTokens(input.slice(i + 2, endIdx), depth + 1),
        });
        i = endIdx + 2;
        continue;
      }
    }

    // Italic *...* or _..._
    if (ch === '*' || ch === '_') {
      // Avoid breaking snake_case words like foo_bar_baz
      const prevChar = i > 0 ? input[i - 1] : '';
      const nextChar = input[i + 1] ?? '';
      const canOpen =
        nextChar !== '' &&
        nextChar !== ' ' &&
        nextChar !== '\t' &&
        !(ch === '_' && /[a-zA-Z0-9]/.test(prevChar));
      if (canOpen) {
        const endIdx = findClosingSingleMarker(input, i + 1, ch);
        if (endIdx !== -1 && endIdx > i + 1) {
          tokens.push({
            type: 'italic',
            children: parseInlineTokens(input.slice(i + 1, endIdx), depth + 1),
          });
          i = endIdx + 1;
          continue;
        }
      }
    }

    pushText(tokens, ch);
    i++;
  }

  return tokens;
}

function findMatchingParen(input: string, openIdx: number): number {
  let depth = 0;
  for (let i = openIdx; i < input.length; i++) {
    if (input[i] === '(') depth++;
    else if (input[i] === ')') {
      depth--;
      if (depth === 0) return i;
    }
  }
  return -1;
}

function findClosingSingleMarker(input: string, start: number, marker: string): number {
  for (let i = start; i < input.length; i++) {
    if (input[i] === '\\') {
      i++;
      continue;
    }
    if (input[i] === marker && input[i - 1] !== ' ' && input[i - 1] !== '\t') {
      if (marker === '_' && i + 1 < input.length && /[a-zA-Z0-9]/.test(input[i + 1])) {
        continue;
      }
      return i;
    }
  }
  return -1;
}

function splitTableRow(line: string): string[] {
  const trimmed = line.trim();
  const inner = trimmed.replace(/^\|/, '').replace(/\|$/, '');
  return inner.split('|').map((cell) => cell.trim());
}

function isTableSeparator(line: string): boolean {
  const trimmed = line.trim();
  if (!trimmed.includes('-')) return false;
  const cells = splitTableRow(trimmed);
  return cells.length > 0 && cells.every((c) => /^:?-{3,}:?$/.test(c));
}

function isFenceStart(line: string): { fenceChar: string; fenceLen: number; lang: string } | null {
  const match = line.match(/^\s{0,3}(`{3,}|~{3,})([^\s`]*)?/);
  if (!match) return null;
  return {
    fenceChar: match[1][0],
    fenceLen: match[1].length,
    lang: (match[2] ?? '').trim(),
  };
}

function isHorizontalRule(line: string): boolean {
  return /^\s{0,3}([-*_])(?:\s*\1){2,}\s*$/.test(line);
}

function isBlockStart(line: string): boolean {
  return (
    isFenceStart(line) !== null ||
    /^\s{0,3}#{1,6}\s+/.test(line) ||
    /^\s{0,3}>\s?/.test(line) ||
    /^\s*[-*+]\s+/.test(line) ||
    /^\s*\d+[.)]\s+/.test(line) ||
    isHorizontalRule(line)
  );
}

export function parseMarkdownBlocks(source: string): MarkdownBlock[] {
  const normalized = source.replace(/\r\n?/g, '\n');
  const lines = normalized.split('\n');
  const blocks: MarkdownBlock[] = [];

  let i = 0;
  while (i < lines.length) {
    const line = lines[i];

    // Blank line
    if (/^\s*$/.test(line)) {
      i++;
      continue;
    }

    // Fenced code block
    const fence = isFenceStart(line);
    if (fence) {
      const codeLines: string[] = [];
      i++;
      while (i < lines.length) {
        const candidate = lines[i];
        const closeRe = new RegExp(`^\\s{0,3}${fence.fenceChar}{${fence.fenceLen},}\\s*$`);
        if (closeRe.test(candidate)) {
          i++;
          break;
        }
        codeLines.push(candidate);
        i++;
      }
      blocks.push({
        type: 'code',
        language: fence.lang,
        code: codeLines.join('\n'),
      });
      continue;
    }

    // ATX Heading
    const headingMatch = line.match(/^\s{0,3}(#{1,6})\s+(.*?)\s*#*\s*$/);
    if (headingMatch) {
      const level = headingMatch[1].length as 1 | 2 | 3 | 4 | 5 | 6;
      blocks.push({
        type: 'heading',
        level,
        children: parseInlineTokens(headingMatch[2]),
      });
      i++;
      continue;
    }

    // Horizontal rule
    if (isHorizontalRule(line)) {
      blocks.push({ type: 'hr' });
      i++;
      continue;
    }

    // Blockquote
    if (/^\s{0,3}>\s?/.test(line)) {
      const quoteLines: string[] = [];
      while (i < lines.length && /^\s{0,3}>\s?/.test(lines[i])) {
        quoteLines.push(lines[i].replace(/^\s{0,3}>\s?/, ''));
        i++;
      }
      blocks.push({
        type: 'blockquote',
        blocks: parseMarkdownBlocks(quoteLines.join('\n')),
      });
      continue;
    }

    // GFM Table
    if (line.includes('|') && i + 1 < lines.length && isTableSeparator(lines[i + 1])) {
      const headers = splitTableRow(line).map((cell) => parseInlineTokens(cell));
      i += 2;
      const rows: InlineToken[][][] = [];
      while (i < lines.length && lines[i].includes('|') && !/^\s*$/.test(lines[i])) {
        rows.push(splitTableRow(lines[i]).map((cell) => parseInlineTokens(cell)));
        i++;
      }
      blocks.push({ type: 'table', headers, rows });
      continue;
    }

    // Unordered list
    if (/^\s*[-*+]\s+/.test(line)) {
      const items: ListItemNode[] = [];
      while (i < lines.length && /^\s*[-*+]\s+/.test(lines[i])) {
        const rawText = lines[i].replace(/^\s*[-*+]\s+/, '');
        const taskMatch = rawText.match(/^\[([ xX])\]\s+(.*)$/);
        if (taskMatch) {
          items.push({
            checked: taskMatch[1].toLowerCase() === 'x',
            children: parseInlineTokens(taskMatch[2]),
          });
        } else {
          items.push({
            children: parseInlineTokens(rawText),
          });
        }
        i++;
      }
      blocks.push({ type: 'list', ordered: false, items });
      continue;
    }

    // Ordered list
    if (/^\s*\d+[.)]\s+/.test(line)) {
      const items: ListItemNode[] = [];
      while (i < lines.length && /^\s*\d+[.)]\s+/.test(lines[i])) {
        const rawText = lines[i].replace(/^\s*\d+[.)]\s+/, '');
        items.push({ children: parseInlineTokens(rawText) });
        i++;
      }
      blocks.push({ type: 'list', ordered: true, items });
      continue;
    }

    // Paragraph (coalesce contiguous non-block lines)
    const paraLines: string[] = [line];
    i++;
    while (i < lines.length && !/^\s*$/.test(lines[i]) && !isBlockStart(lines[i])) {
      if (lines[i].includes('|') && i + 1 < lines.length && isTableSeparator(lines[i + 1])) {
        break;
      }
      paraLines.push(lines[i]);
      i++;
    }
    blocks.push({
      type: 'paragraph',
      children: parseInlineTokens(paraLines.join('\n')),
    });
  }

  return blocks;
}
