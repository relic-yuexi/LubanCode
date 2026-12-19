import React, { useState } from 'react';
import { Check, Copy } from 'lucide-react';
import {
  parseMarkdownBlocks,
  type InlineToken,
  type MarkdownBlock,
} from '../lib/markdown';

function CodeBlock({ language, code }: { language: string; code: string }) {
  const [copied, setCopied] = useState(false);

  const handleCopy = () => {
    if (typeof navigator !== 'undefined' && navigator.clipboard) {
      void navigator.clipboard.writeText(code).then(() => {
        setCopied(true);
        setTimeout(() => setCopied(false), 1600);
      });
    }
  };

  return (
    <div className="md-code-block">
      <div className="md-code-header">
        <span className="md-code-lang">{language || 'text'}</span>
        <button
          type="button"
          className="md-code-copy"
          onClick={handleCopy}
          title="复制代码"
          aria-label="复制代码"
        >
          {copied ? <Check size={13} /> : <Copy size={13} />}
          <span>{copied ? '已复制' : '复制'}</span>
        </button>
      </div>
      <pre className="md-code-pre">
        <code>{code}</code>
      </pre>
    </div>
  );
}

function renderInline(tokens: InlineToken[], keyPrefix: string): React.ReactNode[] {
  return tokens.map((tok, idx) => {
    const key = `${keyPrefix}-${idx}`;
    switch (tok.type) {
      case 'text':
        return <React.Fragment key={key}>{tok.text}</React.Fragment>;
      case 'code':
        return (
          <code key={key} className="md-inline-code">
            {tok.text}
          </code>
        );
      case 'bold':
        return <strong key={key}>{renderInline(tok.children, key)}</strong>;
      case 'italic':
        return <em key={key}>{renderInline(tok.children, key)}</em>;
      case 'strike':
        return <del key={key}>{renderInline(tok.children, key)}</del>;
      case 'link':
        return (
          <a
            key={key}
            className="md-link"
            href={tok.href}
            target="_blank"
            rel="noopener noreferrer"
          >
            {renderInline(tok.label, key)}
          </a>
        );
      default:
        return null;
    }
  });
}

function renderBlock(block: MarkdownBlock, key: string): React.ReactNode {
  switch (block.type) {
    case 'heading': {
      const content = renderInline(block.children, key);
      if (block.level === 1) return <h1 key={key} className="md-h md-h1">{content}</h1>;
      if (block.level === 2) return <h2 key={key} className="md-h md-h2">{content}</h2>;
      if (block.level === 3) return <h3 key={key} className="md-h md-h3">{content}</h3>;
      if (block.level === 4) return <h4 key={key} className="md-h md-h4">{content}</h4>;
      if (block.level === 5) return <h5 key={key} className="md-h md-h5">{content}</h5>;
      return <h6 key={key} className="md-h md-h6">{content}</h6>;
    }
    case 'code':
      return <CodeBlock key={key} language={block.language} code={block.code} />;
    case 'blockquote':
      return (
        <blockquote key={key} className="md-blockquote">
          {block.blocks.map((sub, i) => renderBlock(sub, `${key}-q${i}`))}
        </blockquote>
      );
    case 'list': {
      const items = block.items.map((item, i) => (
        <li key={`${key}-li${i}`} className={item.checked !== undefined ? 'md-task-item' : undefined}>
          {item.checked !== undefined ? (
            <input type="checkbox" checked={item.checked} readOnly aria-label="任务项" />
          ) : null}
          <span>{renderInline(item.children, `${key}-li${i}`)}</span>
        </li>
      ));
      return block.ordered ? (
        <ol key={key} className="md-list md-ol">
          {items}
        </ol>
      ) : (
        <ul key={key} className="md-list md-ul">
          {items}
        </ul>
      );
    }
    case 'table':
      return (
        <div key={key} className="md-table-wrap">
          <table className="md-table">
            <thead>
              <tr>
                {block.headers.map((h, i) => (
                  <th key={`${key}-th${i}`}>{renderInline(h, `${key}-th${i}`)}</th>
                ))}
              </tr>
            </thead>
            <tbody>
              {block.rows.map((row, ri) => (
                <tr key={`${key}-tr${ri}`}>
                  {row.map((cell, ci) => (
                    <td key={`${key}-td${ri}-${ci}`}>{renderInline(cell, `${key}-td${ri}-${ci}`)}</td>
                  ))}
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      );
    case 'hr':
      return <hr key={key} className="md-hr" />;
    case 'paragraph':
      return (
        <p key={key} className="md-p">
          {renderInline(block.children, key)}
        </p>
      );
    default:
      return null;
  }
}

export function MarkdownView({ content, className }: { content: string; className?: string }) {
  const blocks = parseMarkdownBlocks(content);
  return (
    <div className={className ? `md-root ${className}` : 'md-root'}>
      {blocks.map((block, idx) => renderBlock(block, `b${idx}`))}
    </div>
  );
}
