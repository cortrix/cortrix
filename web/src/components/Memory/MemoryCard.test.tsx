import { render, screen } from '@testing-library/react';
import { describe, expect, it, vi } from 'vitest';
import type { MemoryItem } from '../../types/api';
import { MemoryCard } from './MemoryCard';

const memory: MemoryItem = {
  memory_id: 'mem_1',
  content: 'The user prefers concise updates.',
  memory_type: 'preference',
  status: 'active',
  user_id: 'usr_1',
};

describe('MemoryCard', () => {
  it.each([
    ['missing', memory],
    ['invalid', { ...memory, extracted_at: Number.MAX_SAFE_INTEGER }],
  ])('renders a placeholder when the extraction timestamp is %s', (_kind, item) => {
    render(<MemoryCard memory={item} explain={false} onEdit={vi.fn()} onInvalidate={vi.fn()} />);

    expect(screen.getByText(item.content)).toBeInTheDocument();
    expect(screen.getByText('Extracted: —')).toBeInTheDocument();
  });
});
