import { QueryClient, QueryClientProvider } from '@tanstack/react-query';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/react';
import { afterEach, expect, it, vi } from 'vitest';
import { SettingsPage } from '../../components/Settings/SettingsPage';
import { useAppStore } from '../../store/useAppStore';
import type { OperationLogResponse } from '../../types/api';
import { OperationLogPage } from './OperationLogPage';

const initialTimezone = useAppStore.getState().timezone;

afterEach(() => {
  cleanup();
  vi.unstubAllGlobals();
  window.localStorage.removeItem('cortrix-timezone');
  useAppStore.setState({ timezone: initialTimezone });
});

it('applies the timezone selected in Settings to Operation Log timestamps and filters', async () => {
  const transition = Date.parse('2026-09-06T04:00:00.000Z');
  const response: OperationLogResponse = {
    operations: [{
      id: 1,
      timestamp: Date.parse('2026-09-05T18:00:07.000Z'),
      user_id: 'usr_1',
      action: 'memory_create',
      resource_type: 'memory',
    }],
    meta: { total_count: 1, has_next: false },
  };
  const request = vi.fn(async (url: string) => {
    if (url.startsWith('/api/v1/operations?')) return Response.json(response);
    if (url === '/api/v1/auth/api-keys') return Response.json([]);
    return Response.json({ providers: [] });
  });
  vi.stubGlobal('fetch', request);
  vi.stubGlobal('ResizeObserver', class {
    observe() {}
    unobserve() {}
    disconnect() {}
  });
  useAppStore.setState({ timezone: 'UTC' });
  const client = new QueryClient({ defaultOptions: { queries: { retry: false } } });

  render(
    <QueryClientProvider client={client}>
      <SettingsPage />
      <OperationLogPage />
    </QueryClientProvider>,
  );

  expect(await screen.findByRole('cell', { name: '2026-09-05 18:00:07' })).toBeInTheDocument();
  expect(screen.getByRole('columnheader', { name: 'Time (UTC)' })).toBeInTheDocument();
  fireEvent.change(screen.getByTestId('oplog-from-filter'), { target: { value: '2026-09-05' } });
  fireEvent.change(screen.getByTestId('oplog-to-filter'), { target: { value: '2026-09-05' } });
  const requestedRange = (from: number, to: number) => request.mock.calls.some(([url]) => {
    if (!url.startsWith('/api/v1/operations?')) return false;
    const params = new URLSearchParams(url.split('?')[1]);
    return params.get('from_timestamp') === String(from) && params.get('to_timestamp') === String(to);
  });
  await waitFor(() => expect(requestedRange(
    Date.parse('2026-09-05T00:00:00.000Z'),
    Date.parse('2026-09-06T00:00:00.000Z') - 1,
  )).toBe(true));

  fireEvent.click(screen.getByLabelText('Display timezone', { selector: 'button' }));
  fireEvent.click(await screen.findByRole('option', { name: 'America/Santiago' }));

  expect(window.localStorage.getItem('cortrix-timezone')).toBe('America/Santiago');
  expect(await screen.findByRole('cell', { name: '2026-09-05 14:00:07' })).toBeInTheDocument();
  expect(screen.getByRole('columnheader', { name: 'Time (America/Santiago)' })).toBeInTheDocument();
  expect(requestedRange(Date.parse('2026-09-05T04:00:00.000Z'), transition - 1)).toBe(true);
});
