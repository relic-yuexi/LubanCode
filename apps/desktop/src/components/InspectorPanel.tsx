import { useEffect, useState } from 'react';
import {
  Activity,
  ArrowDownToLine,
  Ban,
  Check,
  Clock,
  Copy,
  FileDiff,
  FlaskConical,
  GitBranch,
  Inbox,
  KeyRound,
  Pause,
  Play,
  Plus,
  Radio,
  RefreshCw,
  Settings2,
  SlidersHorizontal,
  Trash2,
  Wifi,
  X,
} from 'lucide-react';
import type {
  ChannelAccount,
  ConfigStatus,
  DiffTable,
  ExperimentJob,
  GatewayServiceStatus,
  IdeaCardRecord,
  IdeaCounts,
  InspectorTab,
  TaskSummary,
  WorkspaceInspectResult,
  WorkspaceSummary,
} from '../types';
import { DiffView } from './DiffView';

interface InspectorPanelProps {
  tab: InspectorTab;
  workspace?: WorkspaceSummary;
  inspect?: WorkspaceInspectResult;
  sessionDiffs: DiffTable[];
  tasks: TaskSummary[];
  ideas: IdeaCardRecord[];
  ideaCounts: IdeaCounts;
  experiments: ExperimentJob[];
  experimentsConfigured: boolean;
  configStatus: ConfigStatus | null;
  channels: ChannelAccount[];
  channelsHint?: string;
  channelsError?: string;
  serviceStatus: GatewayServiceStatus | null;
  isTauri: boolean;
  studioVersion?: string;
  cliVersion?: string;
  hasUpdateAvailable?: boolean;
  showContextRing: boolean;
  onToggleShowContextRing: (show: boolean) => void;
  onSwitchProvider?: (providerName: string, model?: string) => Promise<void>;
  onTabChange: (tab: InspectorTab) => void;
  onClose?: () => void;
  onRefreshInspect: () => void;
  onRefreshTasks: () => void;
  onRefreshIdeas: () => void;
  onIdeaAction: (
    action: 'accept' | 'snooze' | 'dismiss',
    idea: IdeaCardRecord,
  ) => Promise<void>;
  onCreateTask: (payload: {
    prompt: string;
    scheduleKind: 'interval' | 'cron';
    intervalSeconds?: number;
    cronExpr?: string;
  }) => Promise<void>;
  onTaskAction: (
    action: 'pause' | 'resume' | 'cancel' | 'run-now',
    jobId: string,
  ) => Promise<void>;
  onCancelExperiment: (jobId: string) => Promise<void>;
  onSaveConfig: (payload: {
    name?: string;
    baseUrl: string;
    model: string;
    wire: string;
    apiKey?: string;
    keyEnv?: string;
  }) => Promise<{ ok: boolean; detail: string }>;
  onTestConfig: () => Promise<{ reachable: boolean; detail: string }>;
  onGenerateEnrollToken: () => Promise<{
    token?: string;
    fingerprint?: string;
    expiresAtMs?: number;
    error?: string;
  }>;
  onOpenConnectionModal: () => void;
  onOpenUpdateModal?: () => void;
}

export function InspectorPanel(props: InspectorPanelProps) {
  const { tab, workspace, inspect, sessionDiffs, tasks, experiments, configStatus } = props;

  // Task creation state
  const [taskPrompt, setTaskPrompt] = useState('');
  const [scheduleKind, setScheduleKind] = useState<'interval' | 'cron'>('interval');
  const [intervalSeconds, setIntervalSeconds] = useState('3600');
  const [cronExpr, setCronExpr] = useState('0 9 * * 1-5');
  const [showTaskForm, setShowTaskForm] = useState(false);

  // Model config form
  const [providerName, setProviderName] = useState(configStatus?.provider || '');
  const [baseUrl, setBaseUrl] = useState(configStatus?.baseUrl || '');
  const [model, setModel] = useState(configStatus?.model || '');
  const [wire, setWire] = useState(configStatus?.wire || 'openai-chat');
  const [apiKey, setApiKey] = useState('');
  const [keyEnv, setKeyEnv] = useState('');
  const [selectedPresetId, setSelectedPresetId] = useState('');
  const [saveMsg, setSaveMsg] = useState<{ ok: boolean; text: string } | null>(null);
  const [testMsg, setTestMsg] = useState<{ ok: boolean; text: string } | null>(null);

  useEffect(() => {
    if (!configStatus) return;
    if (configStatus.provider) setProviderName(configStatus.provider);
    if (configStatus.baseUrl) setBaseUrl(configStatus.baseUrl);
    if (configStatus.model) setModel(configStatus.model);
    if (configStatus.wire) setWire(configStatus.wire);
  }, [
    configStatus?.provider,
    configStatus?.baseUrl,
    configStatus?.model,
    configStatus?.wire,
  ]);

  // Node enrollment token
  const [enrollResult, setEnrollResult] = useState<{
    token?: string;
    fingerprint?: string;
    expiresAtMs?: number;
    error?: string;
  } | null>(null);
  const [copiedToken, setCopiedToken] = useState(false);

  const handleTaskSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    if (!taskPrompt.trim()) return;
    await props.onCreateTask({
      prompt: taskPrompt.trim(),
      scheduleKind,
      intervalSeconds: scheduleKind === 'interval' ? Number(intervalSeconds) || 3600 : undefined,
      cronExpr: scheduleKind === 'cron' ? cronExpr.trim() : undefined,
    });
    setTaskPrompt('');
    setShowTaskForm(false);
  };

  const handleApplyPreset = (presetId: string) => {
    setSelectedPresetId(presetId);
    const preset = configStatus?.providerPresets?.find((p) => p.id === presetId);
    if (!preset) return;
    setProviderName(preset.id);
    setBaseUrl(preset.baseUrl);
    setWire(preset.wire);
    if (preset.defaultModel) setModel(preset.defaultModel);
    if (preset.keyEnv) setKeyEnv(preset.keyEnv);
  };

  const handleSaveModel = async (e: React.FormEvent) => {
    e.preventDefault();
    setSaveMsg(null);
    const res = await props.onSaveConfig({
      name: providerName.trim() || undefined,
      baseUrl: (baseUrl || configStatus?.baseUrl || '').trim(),
      model: (model || configStatus?.model || '').trim(),
      wire: wire || configStatus?.wire || 'openai-chat',
      apiKey: apiKey.trim() || undefined,
      keyEnv: keyEnv.trim() || undefined,
    });
    setSaveMsg({ ok: res.ok, text: res.detail });
    if (res.ok) setApiKey('');
  };

  const handleTest = async () => {
    setTestMsg(null);
    const res = await props.onTestConfig();
    setTestMsg({ ok: res.reachable, text: res.detail });
  };

  const handleEnroll = async () => {
    const res = await props.onGenerateEnrollToken();
    setEnrollResult(res);
  };

  const copyToken = () => {
    if (!enrollResult?.token || typeof navigator === 'undefined' || !navigator.clipboard) return;
    void navigator.clipboard.writeText(enrollResult.token).then(() => {
      setCopiedToken(true);
      setTimeout(() => setCopiedToken(false), 1500);
    });
  };

  return (
    <aside className="inspector" aria-label="右侧上下文检查器">
      <div className="inspector-tabs">
        <button
          type="button"
          className={`insp-tab ${tab === 'changes' ? 'insp-tab-active' : ''}`}
          onClick={() => props.onTabChange('changes')}
        >
          <FileDiff size={13} />
          <span>变更</span>
        </button>
        <button
          type="button"
          className={`insp-tab ${tab === 'tasks' ? 'insp-tab-active' : ''}`}
          onClick={() => props.onTabChange('tasks')}
        >
          <Clock size={13} />
          <span>任务</span>
        </button>
        <button
          type="button"
          className={`insp-tab ${tab === 'ideas' ? 'insp-tab-active' : ''}`}
          onClick={() => props.onTabChange('ideas')}
        >
          <Inbox size={13} />
          <span>收件箱{props.ideaCounts.pending > 0 ? ` (${props.ideaCounts.pending})` : ''}</span>
        </button>
        <button
          type="button"
          className={`insp-tab ${tab === 'settings' ? 'insp-tab-active' : ''}`}
          onClick={() => props.onTabChange('settings')}
        >
          <Settings2 size={13} />
          <span>设置</span>
        </button>
        {props.onClose && (
          <button
            type="button"
            className="insp-close-btn"
            onClick={props.onClose}
            title="收起面板"
            aria-label="收起面板"
          >
            <X size={14} />
          </button>
        )}
      </div>

      <div className="inspector-body">
        {tab === 'changes' && (
          <div className="insp-section-stack">
            <div className="insp-card">
              <div className="insp-card-head">
                <span className="insp-card-title">
                  <GitBranch size={13} />
                  <span>{workspace?.displayName || '工作区 Git 状态'}</span>
                </span>
                <button
                  type="button"
                  className="icon-btn-xs"
                  onClick={props.onRefreshInspect}
                  title="刷新工作区状态"
                >
                  <RefreshCw size={12} />
                </button>
              </div>
              {inspect ? (
                <>
                  <div className="git-summary mono">
                    <span className="branch-pill">
                      <GitBranch size={10} />
                      {inspect.branch || (inspect.gitOk ? 'HEAD' : '非 Git')}
                    </span>
                    <span className="text-muted">
                      ↑{inspect.aheadCount ?? 0} ↓{inspect.behindCount ?? 0}
                    </span>
                    <span className="text-amber">{inspect.dirtyCount ?? inspect.files.length} 变更</span>
                  </div>
                  {inspect.files.length === 0 ? (
                    <div className="insp-empty">工作区干净</div>
                  ) : (
                    <ul className="git-file-list mono">
                      {inspect.files.map((f, idx) => (
                        <li key={`${f.path}-${idx}`} className="git-file-row">
                          <span className={`git-status git-status-${(f.status || 'M').trim()[0]}`}>
                            {f.status || 'M'}
                          </span>
                          <span className="git-file-path" title={f.path}>
                            {f.path}
                          </span>
                        </li>
                      ))}
                    </ul>
                  )}
                </>
              ) : (
                <div className="insp-empty">选择项目后查看 Git 变更</div>
              )}
            </div>

            <div className="insp-card">
              <div className="insp-card-head">
                <span className="insp-card-title">
                  <FileDiff size={13} />
                  <span>会话 Diff ({sessionDiffs.length})</span>
                </span>
              </div>
              {sessionDiffs.length === 0 ? (
                <div className="insp-empty">当前会话尚无结构化文件 diff</div>
              ) : (
                <div className="insp-diff-list">
                  {sessionDiffs.map((d, i) => (
                    <DiffView key={`${d.path}-${i}`} diff={d} defaultExpanded={i === 0} />
                  ))}
                </div>
              )}
            </div>
          </div>
        )}

        {tab === 'tasks' && (
          <div className="insp-section-stack">
            <div className="insp-card">
              <div className="insp-card-head">
                <span className="insp-card-title">
                  <Clock size={13} />
                  <span>自动化任务 ({tasks.length})</span>
                </span>
                <div className="insp-head-actions">
                  <button
                    type="button"
                    className="icon-btn-xs"
                    onClick={props.onRefreshTasks}
                    title="刷新任务"
                  >
                    <RefreshCw size={12} />
                  </button>
                  <button
                    type="button"
                    className="btn btn-xs btn-secondary"
                    onClick={() => setShowTaskForm((v) => !v)}
                  >
                    <Plus size={11} />
                    <span>新建</span>
                  </button>
                </div>
              </div>

              {showTaskForm && (
                <form className="task-form" onSubmit={handleTaskSubmit}>
                  <textarea
                    className="input input-sm"
                    rows={2}
                    placeholder="定时任务指令…"
                    value={taskPrompt}
                    onChange={(e) => setTaskPrompt(e.target.value)}
                  />
                  <div className="task-form-row">
                    <select
                      className="select select-xs"
                      value={scheduleKind}
                      onChange={(e) => setScheduleKind(e.target.value as 'interval' | 'cron')}
                    >
                      <option value="interval">间隔(秒)</option>
                      <option value="cron">Cron</option>
                    </select>
                    {scheduleKind === 'interval' ? (
                      <input
                        type="number"
                        min={60}
                        className="input input-xs mono"
                        value={intervalSeconds}
                        onChange={(e) => setIntervalSeconds(e.target.value)}
                      />
                    ) : (
                      <input
                        type="text"
                        className="input input-xs mono"
                        value={cronExpr}
                        onChange={(e) => setCronExpr(e.target.value)}
                      />
                    )}
                    <button type="submit" className="btn btn-xs btn-primary">
                      创建
                    </button>
                  </div>
                </form>
              )}

              {tasks.length === 0 ? (
                <div className="insp-empty">暂无定时或后台任务</div>
              ) : (
                <div className="task-list">
                  {tasks.map((t) => (
                    <div key={t.jobId} className="task-item">
                      <div className="task-item-top">
                        <span className="badge badge-muted mono">{t.scheduleKind}</span>
                        <span className={`badge ${t.state === 'active' || t.state === 'scheduled' ? 'badge-ok' : 'badge-amber'}`}>
                          {t.state}
                        </span>
                      </div>
                      <div className="task-prompt">{t.prompt}</div>
                      {t.latest?.outcome && (
                        <div className="task-latest mono text-muted">
                          最近: {t.latest.outcome}
                        </div>
                      )}
                      <div className="task-actions">
                        <button
                          type="button"
                          className="icon-btn-xs"
                          title="立即执行"
                          onClick={() => void props.onTaskAction('run-now', t.jobId)}
                        >
                          <Play size={12} />
                        </button>
                        {t.state === 'paused' ? (
                          <button
                            type="button"
                            className="icon-btn-xs"
                            title="恢复"
                            onClick={() => void props.onTaskAction('resume', t.jobId)}
                          >
                            <Play size={12} />
                          </button>
                        ) : (
                          <button
                            type="button"
                            className="icon-btn-xs"
                            title="暂停"
                            onClick={() => void props.onTaskAction('pause', t.jobId)}
                          >
                            <Pause size={12} />
                          </button>
                        )}
                        <button
                          type="button"
                          className="icon-btn-xs"
                          title="取消任务"
                          onClick={() => void props.onTaskAction('cancel', t.jobId)}
                        >
                          <Trash2 size={12} />
                        </button>
                      </div>
                    </div>
                  ))}
                </div>
              )}
            </div>

            <div className="insp-card">
              <div className="insp-card-head">
                <span className="insp-card-title">
                  <FlaskConical size={13} />
                  <span>远端实验 ({experiments.length})</span>
                </span>
                {!props.experimentsConfigured && (
                  <span className="badge badge-muted">未配置</span>
                )}
              </div>
              {experiments.length === 0 ? (
                <div className="insp-empty">
                  {props.experimentsConfigured ? '暂无实验作业' : 'ExperimentRunner 未配置'}
                </div>
              ) : (
                <div className="task-list">
                  {experiments.map((job) => (
                    <div key={job.jobId} className="task-item">
                      <div className="task-item-top">
                        <span className="mono task-id">{job.jobId}</span>
                        <span className="badge badge-info">{job.state}</span>
                      </div>
                      <div className="task-latest mono text-muted">
                        session: {job.sessionId}
                        {job.exitCode !== null && job.exitCode !== undefined
                          ? ` · exit ${job.exitCode}`
                          : ''}
                      </div>
                      {!job.cancelRequested && job.state !== 'completed' && job.state !== 'failed' && (
                        <div className="task-actions">
                          <button
                            type="button"
                            className="btn btn-xs btn-danger"
                            onClick={() => void props.onCancelExperiment(job.jobId)}
                          >
                            <Ban size={11} />
                            <span>取消</span>
                          </button>
                        </div>
                      )}
                    </div>
                  ))}
                </div>
              )}
            </div>
          </div>
        )}

        {tab === 'settings' && (
          <div className="insp-section-stack">
            {/* UI & Composer Display Preferences */}
            <div className="insp-card">
              <div className="insp-card-head">
                <span className="insp-card-title">
                  <SlidersHorizontal size={13} />
                  <span>界面与对话框显示</span>
                </span>
              </div>
              <label className="settings-toggle-row">
                <div className="settings-toggle-copy">
                  <span className="settings-toggle-title">显示上下文长度圆环</span>
                  <span className="settings-toggle-desc">
                    在输入框右下角以小圆环实时展示当前会话上下文 Token 占用比例
                  </span>
                </div>
                <input
                  type="checkbox"
                  className="settings-switch-input"
                  checked={props.showContextRing}
                  onChange={(e) => props.onToggleShowContextRing(e.target.checked)}
                />
              </label>
            </div>

            {/* Model Config */}
            <div className="insp-card">
              <div className="insp-card-head">
                <span className="insp-card-title">
                  <Settings2 size={13} />
                  <span>模型配置</span>
                </span>
                <span className={`badge ${configStatus?.configured ? 'badge-ok' : 'badge-amber'}`}>
                  {configStatus?.configured ? '已配置' : '待配置'}
                </span>
              </div>

              <div className="config-meta mono">
                <div>Provider: {configStatus?.provider || '—'}</div>
                <div>Key 来源: {configStatus?.keySource || configStatus?.apiKeySource || 'none'}</div>
              </div>

              {(configStatus?.providers ?? []).length > 0 && (
                <div className="settings-provider-pills">
                  {(configStatus?.providers ?? []).map((p) => {
                    const isActive =
                      p.active || (configStatus?.provider && configStatus.provider === p.name);
                    return (
                      <button
                        key={p.name}
                        type="button"
                        className={`provider-chip mono ${isActive ? 'provider-chip-active' : ''}`}
                        onClick={() => {
                          setProviderName(p.name);
                          if (p.baseUrl) setBaseUrl(p.baseUrl);
                          if (p.model) setModel(p.model);
                          if (p.wire) setWire(p.wire);
                          if (p.keyEnv) setKeyEnv(p.keyEnv);
                          void props.onSwitchProvider?.(p.name, p.model);
                        }}
                        title={`切换到 Provider: ${p.name}${p.model ? ` (${p.model})` : ''}`}
                      >
                        <span>{p.name}</span>
                        {isActive && <Check size={11} />}
                      </button>
                    );
                  })}
                </div>
              )}

              <form className="settings-form" onSubmit={handleSaveModel}>
                {(configStatus?.providerPresets ?? []).length > 0 && (
                  <label className="field">
                    <span className="field-label">快速填入网关预设</span>
                    <select
                      className="select select-xs"
                      value={selectedPresetId}
                      onChange={(e) => handleApplyPreset(e.target.value)}
                    >
                      <option value="">选择预设自动填充…</option>
                      {(configStatus?.providerPresets ?? []).map((pr) => (
                        <option key={pr.id} value={pr.id}>
                          {pr.name} ({pr.wire})
                        </option>
                      ))}
                    </select>
                  </label>
                )}

                <label className="field">
                  <span className="field-label">Provider 名称</span>
                  <input
                    className="input input-xs mono"
                    type="text"
                    value={providerName}
                    placeholder={configStatus?.provider || 'default'}
                    onChange={(e) => setProviderName(e.target.value)}
                  />
                </label>

                <label className="field">
                  <span className="field-label">Base URL</span>
                  <input
                    className="input input-xs mono"
                    type="text"
                    value={baseUrl}
                    placeholder={configStatus?.baseUrl || 'https://api.openai.com/v1'}
                    onChange={(e) => setBaseUrl(e.target.value)}
                  />
                </label>
                <label className="field">
                  <span className="field-label">Model</span>
                  <input
                    className="input input-xs mono"
                    type="text"
                    value={model}
                    placeholder={configStatus?.model || 'gpt-4.1'}
                    onChange={(e) => setModel(e.target.value)}
                  />
                </label>
                <label className="field">
                  <span className="field-label">协议 Wire</span>
                  <select
                    className="select select-xs mono"
                    value={wire}
                    onChange={(e) => setWire(e.target.value)}
                  >
                    <option value="openai-chat">openai-chat</option>
                    <option value="openai-responses">openai-responses</option>
                    <option value="anthropic-messages">anthropic-messages</option>
                  </select>
                </label>
                <label className="field">
                  <span className="field-label">API Key (可选覆盖)</span>
                  <input
                    className="input input-xs mono"
                    type="password"
                    value={apiKey}
                    placeholder="留空保持当前密钥"
                    onChange={(e) => setApiKey(e.target.value)}
                  />
                </label>
                <label className="field">
                  <span className="field-label">Key 环境变量 (可选)</span>
                  <input
                    className="input input-xs mono"
                    type="text"
                    value={keyEnv}
                    placeholder="LUBAN_API_KEY"
                    onChange={(e) => setKeyEnv(e.target.value)}
                  />
                </label>

                <div className="settings-btn-row">
                  <button type="submit" className="btn btn-xs btn-primary">
                    保存配置
                  </button>
                  <button type="button" className="btn btn-xs btn-secondary" onClick={handleTest}>
                    <Wifi size={12} />
                    <span>测试 TCP 连通</span>
                  </button>
                </div>

                {saveMsg && (
                  <div className={`feedback-line ${saveMsg.ok ? 'text-emerald' : 'text-danger'}`}>
                    {saveMsg.text}
                  </div>
                )}
                {testMsg && (
                  <div className={`feedback-line ${testMsg.ok ? 'text-emerald' : 'text-danger'}`}>
                    {testMsg.text}
                  </div>
                )}
              </form>
            </div>

            {/* Node Enrollment */}
            <div className="insp-card">
              <div className="insp-card-head">
                <span className="insp-card-title">
                  <KeyRound size={13} />
                  <span>节点接入令牌</span>
                </span>
              </div>
              <p className="insp-desc">生成一次性节点注册令牌，用于远端 Worker 接入控制面。</p>
              <div className="settings-btn-row">
                <button type="button" className="btn btn-xs btn-secondary" onClick={handleEnroll}>
                  生成注册令牌
                </button>
                {props.isTauri && (
                  <button
                    type="button"
                    className="btn btn-xs btn-ghost"
                    onClick={props.onOpenConnectionModal}
                  >
                    连接远程守护…
                  </button>
                )}
              </div>
              {enrollResult?.error && (
                <div className="feedback-line text-danger">{enrollResult.error}</div>
              )}
              {enrollResult?.token && (
                <div className="token-box">
                  <div className="token-row">
                    <code className="mono token-text">{enrollResult.token}</code>
                    <button type="button" className="icon-btn-xs" onClick={copyToken} title="复制">
                      {copiedToken ? <Check size={12} /> : <Copy size={12} />}
                    </button>
                  </div>
                  {enrollResult.fingerprint && (
                    <div className="mono text-muted token-fp">
                      指纹: {enrollResult.fingerprint}
                    </div>
                  )}
                </div>
              )}
            </div>

            {/* Channels & Gateway Status */}
            <div className="insp-card">
              <div className="insp-card-head">
                <span className="insp-card-title">
                  <Radio size={13} />
                  <span>渠道与网关 (只读)</span>
                </span>
                {props.serviceStatus && (
                  <span className={`badge ${props.serviceStatus.running ? 'badge-ok' : 'badge-muted'}`}>
                    <Activity size={10} />
                    {props.serviceStatus.running ? '运行中' : '未运行'}
                  </span>
                )}
              </div>
              {props.channelsError && (
                <div className="feedback-line text-danger">{props.channelsError}</div>
              )}
              {props.channels.length === 0 ? (
                <div className="insp-empty">未配置 IM 渠道账号</div>
              ) : (
                <div className="channel-list">
                  {props.channels.map((ch) => (
                    <div key={`${ch.channelId}:${ch.accountId}`} className="channel-row">
                      <span className={`health-dot ${ch.online ? 'health-healthy' : 'health-offline'}`} />
                      <span className="mono">{ch.channelId}/{ch.accountId}</span>
                      <span className="badge badge-muted">
                        {ch.online ? '在线' : '离线'}
                      </span>
                    </div>
                  ))}
                </div>
              )}
              {props.channelsHint && <p className="insp-desc">{props.channelsHint}</p>}
            </div>

            {/* Version & Updates */}
            {props.onOpenUpdateModal && (
              <div className="insp-card">
                <div className="insp-card-head">
                  <span className="insp-card-title">
                    <ArrowDownToLine size={13} />
                    <span>版本与更新</span>
                  </span>
                  {props.hasUpdateAvailable && (
                    <span className="badge badge-ok">有新版本</span>
                  )}
                </div>
                <p className="insp-desc mono">
                  Studio: {props.studioVersion || '—'} · CLI: {props.cliVersion || '—'}
                </p>
                <div className="settings-btn-row">
                  <button
                    type="button"
                    className="btn btn-xs btn-secondary"
                    onClick={props.onOpenUpdateModal}
                  >
                    <ArrowDownToLine size={12} />
                    <span>检查更新 / 更新说明</span>
                  </button>
                </div>
              </div>
            )}
          </div>
        )}

        {tab === 'ideas' && (
          <div className="insp-section-stack">
            <div className="insp-card">
              <div className="insp-card-head">
                <span className="insp-card-title">
                  <Inbox size={13} />
                  <span>主动收件箱 ({props.ideaCounts.pending})</span>
                </span>
                <button
                  type="button"
                  className="icon-btn-xs"
                  onClick={props.onRefreshIdeas}
                  title="刷新点子卡"
                >
                  <RefreshCw size={12} />
                </button>
              </div>
              {props.ideas.length === 0 ? (
                <div className="insp-empty">
                  暂无待处理建议。可通过 signal/ingest 注入研发或个人助理信号，或通过 idea/propose 推送只读点子卡。
                </div>
              ) : (
                <div className="insp-section-stack">
                  {props.ideas.map((idea) => (
                    <div key={idea.ideaId} className="insp-card">
                      <div className="insp-card-head">
                        <span className="insp-card-title">{idea.title}</span>
                        <span className="badge badge-muted">{idea.riskLevel}</span>
                      </div>
                      {idea.summary && <p className="insp-desc">{idea.summary}</p>}
                      {idea.disclosureHint && (
                        <p className="insp-desc text-muted">{idea.disclosureHint}</p>
                      )}
                      <div className="idea-actions">
                        <button
                          type="button"
                          className="btn btn-xs btn-primary"
                          onClick={() => void props.onIdeaAction('accept', idea)}
                        >
                          <Check size={11} />
                          <span>{idea.proposedPrompt ? '接受并填入' : '接受'}</span>
                        </button>
                        <button
                          type="button"
                          className="btn btn-xs btn-secondary"
                          onClick={() => void props.onIdeaAction('snooze', idea)}
                        >
                          <Clock size={11} />
                          <span>暂缓 1h</span>
                        </button>
                        <button
                          type="button"
                          className="btn btn-xs btn-ghost"
                          onClick={() => void props.onIdeaAction('dismiss', idea)}
                        >
                          <Ban size={11} />
                          <span>忽略</span>
                        </button>
                      </div>
                    </div>
                  ))}
                </div>
              )}
            </div>
          </div>
        )}
      </div>
    </aside>
  );
}
