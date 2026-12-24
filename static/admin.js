import "./network.js";
import { appendManualResetControl } from "./admin-reset.js";
import {
  buildBackendUrl,
  formatAuthSessionLabel,
  hasAuthPasskeyCredential,
  hasStoredPasskeyCredentials,
  isLocalDevelopmentOrigin,
  LOCAL_DEVELOPMENT_ADMIN_TOKEN,
  registerPasskey,
  resolveBackendBase,
  signInWithPasskey,
  signOut,
  storage,
  STORAGE_KEYS as AUTH_STORAGE_KEYS,
} from "./auth.js?v=passkey-relay-20260823-v5";
import {
  AUTH_RELAY_MESSAGE_TYPE,
  isTrustedAuthRelayClientOrigin,
  parseAuthRelayAction,
  parseTrustedAuthRelayOrigin,
} from "./auth-relay.js?v=passkey-relay-20260823-v4";
import { createAdminSnapshotCache } from "./admin-cache.js?v=admin-indexeddb-cache-20260830-v7";
import { bindForegroundRefresh } from "./foreground-refresh.js";
import { setReasoningPlaceholder, updateReasoningSelectForModel } from "./reasoning-select.js";
import { toast } from "./toast.js?v=passport-design-20260922";
import { createSupervisorView } from "./admin-supervisor.js?v=admin-ui-slop-20261219";
const STORAGE_KEYS = {
  rememberToken: AUTH_STORAGE_KEYS.rememberToken,
  token: AUTH_STORAGE_KEYS.token,
  passkeyHandle: AUTH_STORAGE_KEYS.passkeyHandle,
  passkeyCredentialIds: AUTH_STORAGE_KEYS.passkeyCredentialIds,
  expiresPreset: "uos_ai.admin.expires_preset",
  base: AUTH_STORAGE_KEYS.base,
  view: "uos_ai.admin.view",
};

const AUTH_RELAY_TIMEOUT_MS = 120_000;
const API_KEY_REQUEST_LOGS_LIMIT = 20;
const API_KEY_REQUEST_LOGS_TTL_MS = 10_000;
const DEFAULT_FINITE_USAGE_LIMIT = 50;
const DEFAULT_FINITE_PAID_FALLBACK_LIMIT = 1;
const KEY_CHANGES_LIMIT = 20;
const GEMINI_QUOTA_PATH = "/admin/providers/gemini/quota";
const LEGACY_ADMIN_CACHE_STORAGE_KEYS = ["uos_ai.admin.defaults_snapshot", "uos_ai.admin.defaults_models"];
const adminSnapshotCache = createAdminSnapshotCache();
let adminCacheScope = "";
let adminCacheEpoch = 0;

for (const key of LEGACY_ADMIN_CACHE_STORAGE_KEYS) storage.remove(key);

const fetchWithCredentials = (input, init = {}) => {
  const headers = new Headers(init.headers);
  return globalThis.fetch(input, { ...init, headers, credentials: "include" });
};

const requestMethod = (input, init = {}) =>
  String(init.method ?? (input instanceof Request ? input.method : "GET")).toUpperCase();

const adminCacheKeyForRequest = (input, init = {}) => {
  if (!adminCacheScope || requestMethod(input, init) !== "GET") return "";
  let url;
  try {
    url = new URL(input instanceof Request ? input.url : String(input), globalThis.location.origin);
  } catch {
    return "";
  }
  if (url.pathname === GEMINI_QUOTA_PATH) return "";
  if (!url.pathname.startsWith("/admin/") && url.pathname !== "/health/providers") return "";
  url.hash = "";
  url.searchParams.sort();
  return `${url.pathname}${url.search}`;
};

const isAdminMutation = (input, init = {}) => {
  const method = requestMethod(input, init);
  if (method === "GET" || method === "HEAD" || method === "OPTIONS") return false;
  try {
    const url = new URL(input instanceof Request ? input.url : String(input), globalThis.location.origin);
    return url.pathname.startsWith("/admin/");
  } catch {
    return false;
  }
};

const invalidateAdminSnapshotCache = () => {
  const scope = adminCacheScope;
  adminCacheEpoch += 1;
  clearApiKeyRequestLogCaches();
  if (scope) void adminSnapshotCache.clear(scope);
};

const clearAdminSnapshotScope = () => {
  const scope = adminCacheScope;
  adminCacheScope = "";
  adminCacheEpoch += 1;
  clearApiKeyRequestLogCaches();
  if (scope) void adminSnapshotCache.clear(scope);
};

const cacheFreshAdminRead = (response, cacheKey, scope, epoch) => {
  if (!response.ok || !cacheKey || !scope || epoch !== adminCacheEpoch || scope !== adminCacheScope) return;
  if (!response.headers.get("content-type")?.includes("application/json")) return;
  void response
    .clone()
    .json()
    .then((payload) => {
      if (epoch !== adminCacheEpoch || scope !== adminCacheScope) return;
      if (cacheKey.split("?")[0] === "/admin/providers/capacity" && payload) delete payload.prompt_cache_warnings;
      void adminSnapshotCache.write(scope, cacheKey, payload);
    })
    .catch(() => {});
};

const fetch = async (input, init = {}) => {
  const headers = new Headers(init.headers);
  if (!getAdminToken() || (isRemoteRelayOrigin() && relaySessionActive)) headers.delete("Authorization");
  const request = { ...init, headers };
  const cacheKey = adminCacheKeyForRequest(input, request);
  const scope = adminCacheScope;
  const epoch = adminCacheEpoch;
  const response = await fetchWithCredentials(input, request);
  if (cacheKey) cacheFreshAdminRead(response, cacheKey, scope, epoch);
  else if (response.ok && isAdminMutation(input, request)) invalidateAdminSnapshotCache();
  return response;
};

const debounce = (fn, wait = 450) => {
  let timer = null;
  const debounced = (...args) => {
    if (timer) clearTimeout(timer);
    timer = setTimeout(() => {
      timer = null;
      fn(...args);
    }, wait);
  };
  debounced.cancel = () => {
    if (timer) clearTimeout(timer);
    timer = null;
  };
  return debounced;
};

const mustGet = (id) => {
  const el = document.getElementById(id);
  if (!el) throw new Error(`Missing element: #${id}`);
  return el;
};

const tokenInput = mustGet("admin-token");
const rememberTokenInput = mustGet("remember-admin-token");
const showTokenInput = mustGet("show-admin-token");
const authBadge = mustGet("admin-auth-badge");
const passkeyHandleInput = mustGet("admin-passkey-handle");
const passportLoginBtn = mustGet("admin-passport-login");
const passportWidgetLoginBtn = mustGet("admin-passport-login-widget");
const passkeyLoginBtn = mustGet("admin-passkey-login");
const passkeyRegisterBtn = mustGet("admin-passkey-register");
const signOutBtn = mustGet("admin-sign-out");
const passkeyStatus = mustGet("admin-passkey-status");
const baseSelect = mustGet("admin-base");
const basePreview = mustGet("base-preview");
const authWidget = mustGet("view-session");
const authWidgetPanel = mustGet("auth-widget-panel");
const authWidgetToggle = mustGet("auth-widget-toggle");
const authWidgetToggleLabel = mustGet("auth-widget-toggle-label");
const authWidgetClose = mustGet("auth-widget-close");
const loadingTitle = mustGet("admin-loading-title");
const loadingSummary = mustGet("admin-loading-summary");
const loadingGrid = mustGet("admin-loading-grid");
const authGate = mustGet("admin-auth-gate");
const loadingAuthStatus = mustGet("loading-auth-status");
const loadingKeysStatus = mustGet("loading-keys-status");
const loadingUsersStatus = mustGet("loading-users-status");
const loadingKernelStatus = mustGet("loading-kernel-status");
const loadingQueueStatus = mustGet("loading-queue-status");
const loadingPubkeysStatus = mustGet("loading-pubkeys-status");
const loadingDefaultsStatus = mustGet("loading-defaults-status");
const loadingUpstreamStatus = mustGet("loading-upstream-status");
const loadingProvidersStatus = mustGet("loading-providers-status");

const keyNameInput = mustGet("key-name");
const keyUsageLimitInput = mustGet("key-usage-limit");
const keyUsageLimitUnlimitedInput = mustGet("key-usage-limit-unlimited");
const keyUsageWindowInput = mustGet("key-usage-window");
const keyExpiresSelect = mustGet("key-expires");
const keyPaidFallbackEnabledInput = mustGet("key-paid-fallback-enabled");
const keyPaidFallbackLimitInput = mustGet("key-paid-fallback-limit");
const keyPaidFallbackLimitUnlimitedInput = mustGet("key-paid-fallback-limit-unlimited");
const keyPaidFallbackSettings = mustGet("key-paid-fallback-settings");
const createKeyBtn = mustGet("create-key");
const createBadge = mustGet("create-badge");
const createResult = mustGet("create-result");
const keyWindowPreset1m = mustGet("key-window-1m");
const keyWindowPreset1h = mustGet("key-window-1h");
const keyWindowPreset1d = mustGet("key-window-1d");
const keyWindowPreset1w = mustGet("key-window-1w");

const keysBadge = mustGet("keys-badge");
const keysList = mustGet("keys-list");
const keyChangesBadge = mustGet("key-changes-badge");
const keyChangesSummary = mustGet("key-changes-summary");
const keyChangesList = mustGet("key-changes-list");
const keyChangesLoadMoreBtn = mustGet("key-changes-load-more");
const passkeyUsersBadge = mustGet("passkey-users-badge");
const passkeyUsersList = mustGet("passkey-users-list");

const keysTabAll = mustGet("keys-tab-all");
const keysTabActive = mustGet("keys-tab-active");
const keysTabExpired = mustGet("keys-tab-expired");
const keysTabRevoked = mustGet("keys-tab-revoked");

const viewTabKeys = mustGet("view-tab-keys");
const viewTabUsers = mustGet("view-tab-users");
const viewTabKernel = mustGet("view-tab-kernel");
const viewTabPubkeys = mustGet("view-tab-pubkeys");
const viewTabDefaults = mustGet("view-tab-defaults");
const viewTabAnalytics = mustGet("view-tab-analytics");
const viewTabProviders = mustGet("view-tab-providers");
const viewTabErrors = mustGet("view-tab-errors");
const viewTabModels = mustGet("view-tab-models");
const viewTabSupervisor = mustGet("view-tab-supervisor");

const viewLoading = mustGet("view-loading");
const viewKeys = mustGet("view-keys");
const viewUsers = mustGet("view-users");
const viewKernel = mustGet("view-kernel");
const viewPubkeys = mustGet("view-pubkeys");
const viewDefaults = mustGet("view-defaults");
const viewAnalytics = mustGet("view-analytics");
const viewProviders = mustGet("view-providers");
const viewErrors = mustGet("view-errors");
const viewModels = mustGet("view-models");
const viewSupervisor = mustGet("view-supervisor");
const errorsBadge = mustGet("errors-badge");
const errorsUpdated = mustGet("errors-updated");
const errorsRetention = mustGet("errors-retention");
const errorsList = mustGet("errors-list");

const modelsWhitelistSave = mustGet("models-whitelist-save");
const modelsWhitelistBadge = mustGet("models-whitelist-badge");
const modelsSearchInput = mustGet("models-whitelist-search");
const modelsSortSelect = mustGet("models-whitelist-sort");
const modelsOnlySelectedInput = mustGet("models-whitelist-only-selected");
const modelsCheckAllBtn = mustGet("models-whitelist-check-all");
const modelsUncheckAllBtn = mustGet("models-whitelist-uncheck-all");
const modelsInvertBtn = mustGet("models-whitelist-invert");
const modelsDropMissingBtn = mustGet("models-whitelist-drop-missing");
const modelsDiscardBtn = mustGet("models-whitelist-discard");
const modelsReloadBtn = mustGet("models-whitelist-reload");
const modelsMetadataRefreshBtn = mustGet("models-metadata-refresh");
const modelsSummary = mustGet("models-whitelist-summary");
const modelsWarning = mustGet("models-whitelist-warning");
const modelsList = mustGet("models-whitelist-list");
const modelsProviderFilters = document.querySelector("[data-model-filters]");

const providersSelectionSave = mustGet("providers-selection-save");
const providersSelectionBadge = mustGet("providers-selection-badge");
const providersSearchInput = mustGet("providers-selection-search");
const providersSortSelect = mustGet("providers-selection-sort");
const providersOnlyActiveInput = mustGet("providers-selection-only-active");
const providersCheckAllBtn = mustGet("providers-selection-check-all");
const providersUncheckAllBtn = mustGet("providers-selection-uncheck-all");
const providersInvertBtn = mustGet("providers-selection-invert");
const providersDropMissingBtn = mustGet("providers-selection-drop-missing");
const providersDiscardBtn = mustGet("providers-selection-discard");
const providersReloadBtn = mustGet("providers-selection-reload");
const providersSummary = mustGet("providers-selection-summary");
const providersWarning = mustGet("providers-selection-warning");
const providersList = mustGet("providers-selection-list");
const providersTierFilters = document.querySelector("[data-provider-filters]");

const providerCapacityBadge = mustGet("provider-capacity-badge");
const providerCapacityUpdated = mustGet("provider-capacity-updated");
const providerCapacityChart = mustGet("provider-capacity-chart");
const providerCapacityList = mustGet("provider-capacity-list");
const promptCacheWarnings = mustGet("prompt-cache-warnings");
const promptCacheWarningList = mustGet("prompt-cache-warning-list");
const promptCacheWarningOverflow = mustGet("prompt-cache-warning-overflow");
const geminiQuotaCard = mustGet("gemini-quota-card");
const geminiQuotaBadge = mustGet("gemini-quota-badge");
const geminiQuotaDetails = mustGet("gemini-quota-details");
const geminiQuotaBuckets = mustGet("gemini-quota-buckets");
const geminiQuotaStatus = mustGet("gemini-quota-status");
const geminiQuotaRefresh = mustGet("gemini-quota-refresh");
const providerCapacityLedger = mustGet("provider-capacity-ledger");
const subscriptionManagement = mustGet("subscription-management");
const accessSubscriptions = mustGet("access-subscriptions");
const accessSubscriptionsUpdated = mustGet("access-subscriptions-updated");

let currentKeyView = "active";
let currentAdminView = "loading";
let pendingAdminView = null;
let adminAccessState = { checked: false, isAdmin: false, isSuperAdmin: false };
let passportSessionActive = false;
let adminAuthRetryTimer = 0;
let relaySessionActive = false;
let localDevelopmentAutoAuth = false;
let adminPrefetchRunId = 0;
let adminPrefetchSignature = "";
let adminPrefetchPromise = null;
let authWidgetAutoOpened = false;
let allKeys = [];
let keyExpiryTimer = 0;
let refreshKeyRows = () => {};
let keysLoading = false;
let keysLoadedAt = 0;
let providersLoading = false;
let providersLoadId = 0;
let providersLoadedAt = 0;
let providerCapacityLoading = false;
let providerCapacityLoadedAt = 0;
let providerCapacityLoadedForOpen = false;
let latestProviderCapacityChartState = null;
let capacityChartResizeFrame = 0;
let capacityChartScrollState = null;
// The chart follows the newest edge until the visible window moves away from it.
// The DOM position cannot carry that intent on its own: a render that runs while
// the Analytics view is hidden measures a zero-width container, and a remembered
// zero would park the graph at the beginning of the retained history.
let capacityChartFollowsLatest = true;
let capacityChartScrollNeedsVisiblePosition = false;
let latestProviderHealth = null;
let errorsLoading = false;
let errorsLoadId = 0;
let errorsLoadedAt = 0;
const apiKeyRequestLogCache = new Map();
const apiKeyRequestLogPromises = new Map();
const API_KEY_REQUEST_LOG_STATUS_OK = "OK";
const API_KEY_REQUEST_LOG_STATUS_ERROR = "Error";
const API_KEY_REQUEST_LOG_STATUS_UNAVAILABLE = "Unavailable";
const getApiKeyRequestLogCacheKey = (keyId) => {
  if (typeof keyId !== "string") return "";
  const normalized = keyId.trim();
  return normalized || "";
};
const clearApiKeyRequestLogCaches = () => {
  apiKeyRequestLogCache.clear();
  apiKeyRequestLogPromises.clear();
};
const isCurrentApiKeyRequestLogScope = (scope, epoch) =>
  Boolean(scope) && scope === adminCacheScope && epoch === adminCacheEpoch;
const isCurrentApiKeyRequestLogCacheEntry = (entry, scope, epoch) => entry?.scope === scope && entry?.epoch === epoch;
let passkeyUsers = [];
let passkeyUsersLoading = false;
let passkeyUsersLoadedAt = 0;

const accessApiKeys = mustGet("access-api-keys");
const accessGithubRepos = mustGet("access-github-repos");
const accessGithubQueue = mustGet("access-github-queue");
const accessKernelPubkeys = mustGet("access-kernel-pubkeys");

const defaultsModelSelect = mustGet("defaults-model");
const defaultsReasoningSelect = mustGet("defaults-reasoning");
const defaultsKernelLimitInput = mustGet("defaults-kernel-limit");
const defaultsKernelWindowInput = mustGet("defaults-kernel-window");
const defaultsKernelWindowPreset1m = mustGet("defaults-kernel-window-1m");
const defaultsKernelWindowPreset1h = mustGet("defaults-kernel-window-1h");
const defaultsKernelWindowPreset1d = mustGet("defaults-kernel-window-1d");
const defaultsKernelWindowPreset1w = mustGet("defaults-kernel-window-1w");
const defaultsBadge = mustGet("defaults-badge");
const meteredQuotaBadge = mustGet("metered-quota-badge");
const meteredQuotaRemaining = mustGet("metered-quota-remaining");
const meteredQuotaProgress = mustGet("metered-quota-progress");
const meteredQuotaBalance = mustGet("metered-quota-balance");
const meteredQuotaBaseline = mustGet("metered-quota-baseline");
const meteredQuotaLatestRefill = mustGet("metered-quota-latest-refill");
const meteredQuotaInferredCredit = mustGet("metered-quota-inferred-credit");
const meteredQuotaCache = mustGet("metered-quota-cache");
const meteredQuotaConfidence = mustGet("metered-quota-confidence");
const meteredQuotaObserved = mustGet("metered-quota-observed");
const meteredQuotaCycleStarted = mustGet("metered-quota-cycle-started");
let defaultsLoaded = false;
let defaultsSaving = false;
let defaultsSaveQueued = false;
let defaultsSaveQueuedTarget = "";
let defaultsModelMap = new Map();
let defaultsTouched = false;
let defaultsEditRevision = 0;
let defaultsLoadId = 0;
let defaultsLoadedAt = 0;
let cancelDefaultsSaveSchedule = () => {};

const kernelListBadge = mustGet("kernel-list-badge");
const kernelAttention = mustGet("kernel-attention");
const kernelList = mustGet("kernel-list");
const kernelQueueBadge = mustGet("kernel-queue-badge");
const kernelQueueList = mustGet("kernel-queue-list");
const kernelFilterInput = mustGet("kernel-filter");
const kernelShowSelect = mustGet("kernel-show");
const kernelSortSelect = mustGet("kernel-sort");
const kernelNewToggle = mustGet("kernel-new-toggle");
const kernelNewPanel = mustGet("kernel-new-panel");
const kernelNewOwnerInput = mustGet("kernel-new-owner");
mustGet("kernel-new-repo-field");
const kernelNewRepoInput = mustGet("kernel-new-repo");
const kernelNewLimitInput = mustGet("kernel-new-limit");
const kernelNewWindowInput = mustGet("kernel-new-window");
const kernelNewExpiresInput = mustGet("kernel-new-expires");
const kernelNewNeverInput = mustGet("kernel-new-never");
const kernelNewPreset1m = mustGet("kernel-new-window-1m");
const kernelNewPreset1h = mustGet("kernel-new-window-1h");
const kernelNewPreset1d = mustGet("kernel-new-window-1d");
const kernelNewPreset1w = mustGet("kernel-new-window-1w");
const kernelNewSaveBtn = mustGet("kernel-new-save");
const kernelNewBadge = mustGet("kernel-new-badge");
const kernelPubKeysBadge = mustGet("kernel-pubkeys-badge");
const kernelPubKeysList = mustGet("kernel-pubkeys-list");
const kernelPubKeyAppIdInput = mustGet("kernel-pubkey-app-id");
const kernelPubKeyOwnerInput = mustGet("kernel-pubkey-owner");
const kernelPubKeyPemInput = mustGet("kernel-pubkey-pem");
const kernelPubKeyCreateBtn = mustGet("kernel-pubkey-create");
const kernelPubKeyCreateBadge = mustGet("kernel-pubkey-create-badge");
let kernelListLoadId = 0;
let kernelListLoadedAt = 0;
let kernelNewSaving = false;
let kernelListRecords = { org: [], repo: [] };
let kernelQueueItems = [];
let kernelQueueLoading = false;
let kernelQueueLoadedAt = 0;
let kernelPubKeys = [];
let kernelPubKeysLoading = false;
let kernelPubKeysLoadedAt = 0;
let kernelPubKeysSaving = false;
const kernelOrgRepoAccordionState = new Map();
let kernelPolicyState = {
  available: false,
  message: "",
  orgAvailable: false,
  repoAvailable: false,
  orgLimits: new Map(),
  repoLimits: new Map(),
};

const RESTING_BADGE_LABELS = new Set(["idle", "not loaded", "waiting", "not checked", "not sampled"]);
const setBadge = (badge, state, text) => {
  const label = String(text ?? "").trim();
  const resting = !label || RESTING_BADGE_LABELS.has(label.toLowerCase());
  badge.dataset.state = state;
  if (resting) badge.dataset.resting = "true";
  else delete badge.dataset.resting;
  badge.textContent = resting ? "" : text;
};

const loadingStatusElements = {
  auth: loadingAuthStatus,
  keys: loadingKeysStatus,
  users: loadingUsersStatus,
  kernel: loadingKernelStatus,
  queue: loadingQueueStatus,
  pubkeys: loadingPubkeysStatus,
  defaults: loadingDefaultsStatus,
  upstream: loadingUpstreamStatus,
  providers: loadingProvidersStatus,
};

const setLoadingStatus = (key, state, text) => {
  const el = loadingStatusElements[key];
  if (!el) return;
  setBadge(el, state, text);
};

const setLoadingSummary = (text) => {
  loadingSummary.textContent = text;
};

const updateLoadingAuthStatus = () => {
  if (!adminAccessState.checked) {
    setLoadingStatus("auth", "unknown", "Checking");
    return;
  }
  if (adminAccessState.isAdmin) {
    setLoadingStatus("auth", "ok", "Admin");
    return;
  }
  setLoadingStatus("auth", "bad", "Sign in");
};

const syncLoadingGate = () => {
  const preparing = adminAccessState.isAdmin || (!adminAccessState.checked && hasAdminCredential());
  const authWidgetExpanded = document.body.dataset.authWidget === "expanded";
  authGate.hidden = preparing || authWidgetExpanded;
  loadingGrid.hidden = !preparing;
  loadingTitle.textContent = preparing ? "Preparing admin console" : "Sign in to manage the gateway";
};

const resetLoadingPrefetchStatuses = (text = "Waiting") => {
  ["keys", "users", "kernel", "queue", "pubkeys", "defaults", "upstream", "providers"].forEach((key) => {
    setLoadingStatus(key, "unknown", text);
  });
};

const setAuthBadge = (state, text) => setBadge(authBadge, state, text);
const setPasskeyStatus = (state, text) => setBadge(passkeyStatus, state, text);

const setAuthWidgetOpen = (open, options = {}) => {
  const expanded = Boolean(open);
  authWidgetAutoOpened = expanded && options.auto === true;
  document.body.dataset.authWidget = expanded ? "expanded" : "collapsed";
  authWidget.setAttribute("aria-expanded", expanded ? "true" : "false");
  authWidgetPanel.hidden = !expanded;
  authWidgetToggle.setAttribute("aria-expanded", expanded ? "true" : "false");
  authWidgetToggle.setAttribute("aria-label", expanded ? "Collapse authentication" : "Open authentication");
  authWidgetToggle.dataset.tooltip = expanded ? "Collapse authentication" : "Open authentication";
  authWidgetToggleLabel.textContent = expanded ? "Close" : "Session";
  syncLoadingGate();
  if (expanded && options.focus) {
    globalThis.requestAnimationFrame(() => authWidgetPanel.focus({ preventScroll: true }));
  }
};

const setSignedInState = (signedIn, options = {}) => {
  const deviceRegistered = options.deviceRegistered ?? hasStoredPasskeyCredentials();
  const canRegisterPasskey = options.canRegisterPasskey ?? false;
  passportLoginBtn.hidden = signedIn;
  passportWidgetLoginBtn.hidden = signedIn;
  passkeyLoginBtn.hidden = signedIn;
  passkeyRegisterBtn.hidden =
    isAuthRelayMode || isRemoteRelayOrigin() || deviceRegistered || (signedIn && !canRegisterPasskey);
  signOutBtn.hidden = !signedIn;
  if (signedIn) setPasskeyStatus("ok", options.statusText ?? "Signed in");
  else setPasskeyStatus("unknown", "Signed out");
};
const setCreateBadge = (state, text) => setBadge(createBadge, state, text);
const setKeysBadge = (state, text) => setBadge(keysBadge, state, text);
const setPasskeyUsersBadge = (state, text) => setBadge(passkeyUsersBadge, state, text);
const setDefaultsBadge = (state, text) => setBadge(defaultsBadge, state, text);
const setMeteredQuotaBadge = (state, text) => setBadge(meteredQuotaBadge, state, text);
const setKernelListBadge = (state, text) => setBadge(kernelListBadge, state, text);
const setKernelNewBadge = (state, text) => setBadge(kernelNewBadge, state, text);
const setKernelQueueBadge = (state, text) => setBadge(kernelQueueBadge, state, text);
const setKernelPubKeysBadge = (state, text) => setBadge(kernelPubKeysBadge, state, text);
const setKernelPubKeyCreateBadge = (state, text) => setBadge(kernelPubKeyCreateBadge, state, text);
const setKernelAttention = (text) => {
  if (!text) {
    kernelAttention.textContent = "";
    kernelAttention.hidden = true;
    return;
  }
  kernelAttention.textContent = text;
  kernelAttention.hidden = false;
};

const resetKernelPolicyState = () => {
  kernelPolicyState = {
    available: false,
    message: "",
    orgAvailable: false,
    repoAvailable: false,
    orgLimits: new Map(),
    repoLimits: new Map(),
  };
};

const getBaseChoice = () => (baseSelect.value === "ai" ? "ai" : "local");

const resolveBaseUrl = () => resolveBackendBase(getBaseChoice());

const apiUrl = (path) => {
  const endpoint = new URL(buildBackendUrl(path, resolveBaseUrl()));
  if (isRemoteRelayOrigin() && endpoint.origin === PASSKEY_CANONICAL_ORIGIN) {
    endpoint.searchParams.set("cors_origin", globalThis.location.origin);
  }
  return endpoint.toString();
};

const updateBasePreview = () => {
  basePreview.textContent = resolveBaseUrl();
};

const pageUrl = new URL(globalThis.location.href);
const authRelayOrigin = parseTrustedAuthRelayOrigin(pageUrl.searchParams.get("auth_relay_origin"));
const authRelayAction = parseAuthRelayAction(pageUrl.searchParams.get("auth_relay_action"));
const isAuthRelayMode = Boolean(authRelayOrigin && authRelayAction && globalThis.opener);

const getPasskeyBaseUrl = () => (isAuthRelayMode ? globalThis.location.origin : resolveBaseUrl());

const PASSKEY_CANONICAL_ORIGIN = "https://ai.ubq.fi";
const isRemoteRelayOrigin = () => isTrustedAuthRelayClientOrigin(globalThis.location.origin);

const getAdminToken = () => tokenInput.value.trim();
const hasAdminCredential = () => Boolean(getAdminToken()) || relaySessionActive || adminAccessState.isAdmin;

const canUseLocalDevelopmentAuth = () => isLocalDevelopmentOrigin() && getBaseChoice() === "local";

const setAdminSnapshotScopeFromAuth = (auth) => {
  const method = typeof auth?.method?.kind === "string" ? auth.method.kind : "";
  const tokenFingerprint = typeof auth?.token?.sha256_12 === "string" ? auth.token.sha256_12 : "";
  const passkeyUserId = typeof auth?.method?.user?.id === "string" ? auth.method.user.id : "";
  const localDevelopmentPrincipal = method === "disabled" && canUseLocalDevelopmentAuth() ? "local-development" : "";
  const passportPrincipal = typeof auth?.principal === "string" ? auth.principal : "";
  const principal =
    tokenFingerprint || passportPrincipal || (passkeyUserId ? `${method}:${passkeyUserId}` : localDevelopmentPrincipal);
  if (!method || !principal) {
    clearAdminSnapshotScope();
    return false;
  }
  const target = new URL(resolveBaseUrl()).origin;
  const nextScope = `v1:${target}:${method}:${principal}`;
  if (adminCacheScope === nextScope) return true;
  clearAdminSnapshotScope();
  clearApiKeyRequestLogCaches();
  adminCacheScope = nextScope;
  return true;
};

const readAdminSnapshot = (path) => {
  const scope = adminCacheScope;
  if (!scope) return Promise.resolve(null);
  const cacheKey = adminCacheKeyForRequest(apiUrl(path));
  return cacheKey ? adminSnapshotCache.read(scope, cacheKey) : Promise.resolve(null);
};

const applyLocalDevelopmentAuth = () => {
  if (!canUseLocalDevelopmentAuth() || getAdminToken()) return false;
  tokenInput.value = LOCAL_DEVELOPMENT_ADMIN_TOKEN;
  localDevelopmentAutoAuth = true;
  return true;
};

const clearLocalDevelopmentAuth = () => {
  if (!localDevelopmentAutoAuth) return false;
  tokenInput.value = "";
  localDevelopmentAutoAuth = false;
  return true;
};

const isAdminAuthCheckPending = () => Boolean(getAdminToken()) && !adminAccessState.checked;

const openAuthWidgetForAuth = (options = {}) => setAuthWidgetOpen(true, { ...options, auto: true });

const closeAutoOpenedAuthWidget = () => {
  if (authWidgetAutoOpened) setAuthWidgetOpen(false);
};

const getPasskeyHandle = () => passkeyHandleInput.value.trim();

const logPasskeyUsername = (handle) => {
  const username = (handle ?? "").trim();
  if (username) console.info("[ai.ubq.fi] passkey username:", username);
};

const persistTokenIfEnabled = () => {
  if (!rememberTokenInput.checked) return;
  const token = getAdminToken();
  if (token) storage.set(STORAGE_KEYS.token, token);
  else storage.remove(STORAGE_KEYS.token);
};

const persistPasskeyHandle = () => {
  const handle = getPasskeyHandle();
  if (handle) storage.set(STORAGE_KEYS.passkeyHandle, handle);
  else storage.remove(STORAGE_KEYS.passkeyHandle);
};

const schedulePasskeyHandlePersist = debounce(() => {
  persistPasskeyHandle();
}, 500);

const setPasskeyHandleValue = (handle) => {
  passkeyHandleInput.value = handle ?? "";
  persistPasskeyHandle();
  logPasskeyUsername(handle);
};

const applySignedInToken = (token, options = {}) => {
  tokenInput.value = token;
  rememberTokenInput.checked = true;
  storage.set(STORAGE_KEYS.rememberToken, "1");
  storage.set(STORAGE_KEYS.token, token);
  setSignedInState(true, options);
  tokenInput.dispatchEvent(new Event("input", { bubbles: true }));
};

const postAuthRelayResult = (result) => {
  if (!isAuthRelayMode || result?.relay_session !== true) return false;
  globalThis.opener.postMessage(
    {
      type: AUTH_RELAY_MESSAGE_TYPE,
      authenticated: true,
      handle: result.handle ?? getPasskeyHandle(),
      expires_at_ms: result.expires_at_ms ?? null,
    },
    authRelayOrigin
  );
  setPasskeyStatus("ok", "Signed in. Returning to the requesting admin...");
  setTimeout(() => globalThis.close(), 300);
  return true;
};

const formatPasskeyLoginError = (error) => {
  const message = error?.message ?? "Passkey sign-in failed";
  if (
    !isAuthRelayMode &&
    isLocalDevelopmentOrigin() &&
    /invalid passkey assertion|unknown passkey|passkey account not found|no passkeys registered/i.test(message)
  ) {
    return `${message}. This origin uses localhost passkeys; choose ai.ubq.fi or add a local passkey with the fallback token.`;
  }
  return message;
};

let authRelayRequest = null;
const requestRemotePasskeySession = () => {
  if (!isRemoteRelayOrigin()) {
    return Promise.reject(new Error("Remote passkey relay is available only from an approved Deno Deploy origin."));
  }
  if (authRelayRequest) return authRelayRequest;
  const targetOrigin = PASSKEY_CANONICAL_ORIGIN;
  const relayUrl = new URL("/admin", targetOrigin);
  relayUrl.searchParams.set("auth_relay_origin", globalThis.location.origin);
  relayUrl.searchParams.set("auth_relay_action", "passkey-login");

  const popup = globalThis.open(relayUrl.toString(), "uos_ai_admin_auth_relay", "popup,width=520,height=720");
  if (!popup) {
    return Promise.reject(new Error("Allow the ai.ubq.fi sign-in popup, then try again."));
  }

  authRelayRequest = new Promise((resolve, reject) => {
    let finished = false;
    let closedTimer = 0;
    let timeout = 0;
    const cleanup = () => {
      globalThis.removeEventListener("message", onMessage);
      if (closedTimer) globalThis.clearInterval(closedTimer);
      if (timeout) globalThis.clearTimeout(timeout);
    };
    const finish = (fn, value) => {
      if (finished) return;
      finished = true;
      cleanup();
      fn(value);
    };
    const onMessage = (event) => {
      if (event.origin !== targetOrigin) return;
      const data = event.data;
      if (!data || data.type !== AUTH_RELAY_MESSAGE_TYPE || data.authenticated !== true) return;
      try {
        popup.close();
      } catch {
        // ignore
      }
      finish(resolve, data);
    };
    globalThis.addEventListener("message", onMessage);
    closedTimer = globalThis.setInterval(() => {
      if (!popup.closed) return;
      finish(reject, new Error("The ai.ubq.fi sign-in window was closed."));
    }, 1000);
    timeout = globalThis.setTimeout(() => {
      finish(reject, new Error("Timed out waiting for ai.ubq.fi sign-in."));
    }, AUTH_RELAY_TIMEOUT_MS);
  }).finally(() => {
    authRelayRequest = null;
  });

  return authRelayRequest;
};

const signInAdminWithPasskey = async () => {
  if (!isAuthRelayMode && isRemoteRelayOrigin()) {
    const relay = await requestRemotePasskeySession();
    if (relay.handle) setPasskeyHandleValue(relay.handle);
    relaySessionActive = false;
    const authenticated = await testAdminToken({ allowBearerFallback: false });
    if (!authenticated || !relaySessionActive) {
      relaySessionActive = false;
      throw new Error("The ai.ubq.fi sign-in session was not established.");
    }
    setPasskeyStatus("ok", "Passkey signed in");
    return relay;
  }

  const result = await signInWithPasskey({
    baseUrl: getPasskeyBaseUrl(),
    audienceOrigin: isAuthRelayMode ? authRelayOrigin : "",
  });
  if (result.handle) setPasskeyHandleValue(result.handle);
  if (isAuthRelayMode) {
    setPasskeyStatus("ok", "Passkey signed in");
    postAuthRelayResult(result);
    return result;
  }
  applySignedInToken(result.token, { deviceRegistered: true });
  setPasskeyStatus("ok", "Passkey signed in");
  return result;
};

const runPasskeyLogin = async ({ automatic = false } = {}) => {
  setPasskeyStatus("unknown", automatic ? "Starting passkey sign-in..." : "Signing in...");
  passkeyLoginBtn.disabled = true;
  passkeyRegisterBtn.disabled = true;
  try {
    return await signInAdminWithPasskey();
  } catch (error) {
    setSignedInState(false);
    const message = formatPasskeyLoginError(error);
    setPasskeyStatus(
      automatic ? "unknown" : "bad",
      automatic ? `${message} Click the sign-in button to continue.` : message
    );
    return null;
  } finally {
    passkeyLoginBtn.disabled = false;
    passkeyRegisterBtn.disabled = false;
  }
};

const getRegistrationAdminToken = () => {
  const token = getAdminToken();
  if (!isRemoteRelayOrigin()) return token;
  if (relaySessionActive) return "";
  if (token) return token;
  throw new Error("Register a passkey from the ai.ubq.fi admin page.");
};

const restoreSettings = () => {
  const remember = storage.get(STORAGE_KEYS.rememberToken) === "1";
  rememberTokenInput.checked = remember;
  if (remember) tokenInput.value = storage.get(STORAGE_KEYS.token) ?? "";
  passkeyHandleInput.value = storage.get(STORAGE_KEYS.passkeyHandle) ?? "";
  keyExpiresSelect.value = storage.get(STORAGE_KEYS.expiresPreset) ?? "quarter";
  const localHttpOrigin = globalThis.location.protocol === "http:";
  baseSelect.value = isRemoteRelayOrigin() ? "ai" : localHttpOrigin ? "local" : (storage.get(STORAGE_KEYS.base) ?? "local");
  if (isRemoteRelayOrigin()) storage.set(STORAGE_KEYS.base, "ai");
  else if (localHttpOrigin) storage.set(STORAGE_KEYS.base, "local");
  applyLocalDevelopmentAuth();
  updateBasePreview();
};

const clearCreateResult = () => {
  createResult.textContent = "";
  createResult.hidden = true;
};

/** Parses a finite non-negative integer request limit; null when malformed. */
const parseFiniteUsageLimit = (raw) => {
  const trimmed = String(raw ?? "").trim();
  if (!trimmed) return null;
  const parsed = Number(trimmed);
  if (!Number.isFinite(parsed) || parsed < 0) return null;
  return Math.trunc(parsed);
};

/** Parses a finite positive credit cap with at most six decimals; null when malformed. */
const parseFinitePaidFallbackLimit = (raw) => {
  const trimmed = String(raw ?? "").trim();
  if (!trimmed) return null;
  const parsed = Number(trimmed);
  if (!Number.isFinite(parsed) || parsed <= 0) return null;
  const scaled = parsed * MICROCREDITS_PER_CREDIT;
  if (Math.abs(scaled - Math.round(scaled)) > 0.000001) return null;
  return Math.round(scaled) / MICROCREDITS_PER_CREDIT;
};

/** A finite value worth restoring when an Unlimited checkbox is unchecked. */
const finiteValueOrFallback = (raw, fallback, options = {}) => {
  const trimmed = String(raw ?? "").trim();
  const parsed = Number(trimmed);
  if (!trimmed || !Number.isFinite(parsed) || parsed < 0 || (options.positive && parsed <= 0)) return String(fallback);
  return trimmed;
};

let lastFiniteUsageLimitValue = String(DEFAULT_FINITE_USAGE_LIMIT);
let lastFinitePaidFallbackLimitValue = String(DEFAULT_FINITE_PAID_FALLBACK_LIMIT);

const syncCreateUsageLimitControls = () => {
  const unlimited = keyUsageLimitUnlimitedInput.checked;
  keyUsageLimitInput.disabled = unlimited;
  keyUsageLimitInput.required = !unlimited;
};

const syncCreatePaidFallbackControls = () => {
  const enabled = keyPaidFallbackEnabledInput.checked;
  const unlimited = keyPaidFallbackLimitUnlimitedInput.checked;
  keyPaidFallbackSettings.hidden = !enabled;
  keyPaidFallbackLimitInput.disabled = !enabled || unlimited;
  keyPaidFallbackLimitInput.required = enabled && !unlimited;
};

const clearKeysListLoading = () => {
  delete keysList.dataset.loading;
  keysList.removeAttribute("aria-busy");
};

const setKeysListLoading = () => {
  keysList.textContent = "";
  keysList.dataset.loading = "true";
  keysList.setAttribute("aria-busy", "true");
  for (let i = 0; i < 3; i++) {
    const row = document.createElement("article");
    row.dataset.keySkeleton = "row";
    row.setAttribute("aria-hidden", "true");

    const title = document.createElement("span");
    title.dataset.keySkeletonLine = "title";
    const meta = document.createElement("span");
    meta.dataset.keySkeletonLine = "meta";

    row.appendChild(title);
    row.appendChild(meta);
    keysList.appendChild(row);
  }
};

const setKeyListMessage = (text) => {
  clearKeysListLoading();
  keysList.textContent = "";
  const message = document.createElement("p");
  message.dataset.empty = "keys";
  message.textContent = text;
  keysList.appendChild(message);
};

const setPasskeyUsersMessage = (text) => {
  passkeyUsersList.textContent = "";
  const message = document.createElement("p");
  message.dataset.empty = "passkey-users";
  message.textContent = text;
  passkeyUsersList.appendChild(message);
};

const dateFormatter = new Intl.DateTimeFormat(undefined, {
  year: "numeric",
  month: "short",
  day: "2-digit",
  hour: "2-digit",
  minute: "2-digit",
});

const formatDate = (ms) => {
  if (typeof ms !== "number" || !Number.isFinite(ms)) return "unknown";
  return dateFormatter.format(new Date(ms));
};

const formatExpires = (ms) => (ms === -1 ? "Never" : formatDate(ms));

const isExpiredAt = (ms) => typeof ms === "number" && Number.isFinite(ms) && ms !== -1 && ms <= Date.now();

const getApiKeyStatus = (key) => {
  if (key?.revoked_at_ms) return "revoked";
  return isExpiredAt(key?.expires_at_ms) ? "expired" : "active";
};

const scheduleKeyExpiryRefresh = () => {
  if (keyExpiryTimer) globalThis.clearTimeout(keyExpiryTimer);
  keyExpiryTimer = 0;
  const now = Date.now();
  const nextExpiry = allKeys.reduce((next, key) => {
    const expiresAtMs = key?.expires_at_ms;
    return typeof expiresAtMs === "number" && Number.isFinite(expiresAtMs) && expiresAtMs > now
      ? Math.min(next, expiresAtMs)
      : next;
  }, Number.POSITIVE_INFINITY);
  if (!Number.isFinite(nextExpiry)) return;
  keyExpiryTimer = globalThis.setTimeout(
    () => {
      keyExpiryTimer = 0;
      refreshKeyRows();
    },
    Math.min(2_147_483_647, Math.max(0, nextExpiry - now + 1))
  );
};

const numberFormatter = new Intl.NumberFormat();
const compactNumberFormatter = new Intl.NumberFormat(undefined, { notation: "compact", maximumFractionDigits: 1 });
const creditFormatter = new Intl.NumberFormat(undefined, {
  minimumFractionDigits: 0,
  maximumFractionDigits: 6,
});
const decimalFormatter = new Intl.NumberFormat(undefined, {
  minimumFractionDigits: 0,
  maximumFractionDigits: 6,
});
const quotaPercentFormatter = new Intl.NumberFormat(undefined, {
  minimumFractionDigits: 0,
  maximumFractionDigits: 2,
});
const MICROCREDITS_PER_CREDIT = 1_000_000;

const toNumber = (value) => {
  if (typeof value !== "number" || !Number.isFinite(value)) return 0;
  return Math.trunc(value);
};

const formatNumber = (value) => numberFormatter.format(toNumber(value));
const formatCompactNumber = (value) => compactNumberFormatter.format(toNumber(value));
const formatByteSize = (value) => {
  if (typeof value !== "number" || !Number.isFinite(value) || value <= 0) return "0 B";
  const units = ["B", "KiB", "MiB", "GiB", "TiB"];
  let size = value;
  let unit = 0;
  while (size >= 1024 && unit < units.length - 1) {
    size /= 1024;
    unit += 1;
  }
  return `${unit === 0 ? formatNumber(Math.round(size)) : size.toFixed(size >= 100 ? 0 : 1)} ${units[unit]}`;
};
const formatDecimal = (value) => {
  if (typeof value !== "number" || !Number.isFinite(value)) return "unknown";
  return decimalFormatter.format(value);
};
const formatCredits = (value) => {
  if (typeof value !== "number" || !Number.isFinite(value)) return "unknown";
  return `${creditFormatter.format(value)} credits`;
};
const formatPaidFallbackLimit = (value) => (value === -1 ? "Unlimited" : formatCredits(value));
const formatMicrocreditsAsCredits = (value) => {
  if (typeof value !== "number" || !Number.isFinite(value)) return "unknown";
  return formatCredits(value / MICROCREDITS_PER_CREDIT);
};
const formatOptionalText = (value) => {
  if (typeof value !== "string") return "unknown";
  const trimmed = value.trim();
  return trimmed ? trimmed : "unknown";
};

const providerBadgeState = (state) => (state === "healthy" ? "ok" : state === "unknown" ? "unknown" : "bad");

const providerStateLabel = (health) => {
  const state = formatOptionalText(health?.state);
  return health?.stale === true ? `${state} · stale` : state;
};

const appendProviderFact = (list, label, value) => {
  const item = document.createElement("div");
  const term = document.createElement("dt");
  const description = document.createElement("dd");
  term.textContent = label;
  description.textContent = value;
  item.append(term, description);
  list.appendChild(item);
};

const capacityBadgeState = (state) => (state === "available" ? "ok" : state === "stale" ? "unknown" : "bad");

const capacityStateLabel = (state) => {
  if (state === "available") return "Live";
  if (state === "stale") return "Quota stale";
  return "Quota unavailable";
};

const formatCapacityTimestamp = (value, unavailable = "Not reported") =>
  typeof value === "number" && Number.isFinite(value) ? formatDate(value) : unavailable;

const formatCapacityPercent = (value) =>
  typeof value === "number" && Number.isFinite(value) ? `${quotaPercentFormatter.format(value)}%` : "Not reported";

const capacityRemainingPercent = (usedPercent) =>
  typeof usedPercent === "number" && Number.isFinite(usedPercent)
    ? Math.max(0, Math.min(100, 100 - usedPercent))
    : null;

const capacityProgressTone = (remainingPercent) => {
  if (remainingPercent === null) return "unavailable";
  if (remainingPercent <= 10) return "critical";
  if (remainingPercent <= 25) return "warning";
  return "healthy";
};

const renderCapacityUsage = (label, remainingPercent, { text, showProgress = true } = {}) => {
  const usage = document.createElement("div");
  usage.dataset.capacityUsage = "";
  const remaining = document.createElement("div");
  remaining.dataset.capacityRemaining = "";
  const remainingValue = document.createElement("strong");
  remainingValue.textContent =
    text ?? (remainingPercent === null ? "Not reported" : `${formatCapacityPercent(remainingPercent)} remaining`);
  remaining.appendChild(remainingValue);
  usage.appendChild(remaining);
  if (!showProgress) return usage;
  const progress = document.createElement("div");
  progress.dataset.capacityProgress = "";
  progress.dataset.tone = capacityProgressTone(remainingPercent);
  progress.setAttribute("role", "progressbar");
  progress.setAttribute("aria-label", `${label} remaining capacity`);
  progress.setAttribute("aria-valuemin", "0");
  progress.setAttribute("aria-valuemax", "100");
  if (remainingPercent === null) {
    progress.dataset.state = "unavailable";
    progress.setAttribute("aria-valuetext", "Remaining capacity not reported");
  } else {
    progress.style.setProperty("--capacity-progress", String(remainingPercent / 100));
    progress.setAttribute("aria-valuenow", String(remainingPercent));
    progress.setAttribute("aria-valuetext", `${formatCapacityPercent(remainingPercent)} remaining`);
  }
  usage.appendChild(progress);
  return usage;
};

const renderCapacityWindow = (container, label, window, observedAtMs) => {
  const card = document.createElement("section");
  card.dataset.capacityWindow = "";
  const title = document.createElement("h4");
  title.textContent = label;
  const usage = renderCapacityUsage(label, capacityRemainingPercent(window?.used_percent));
  const facts = document.createElement("dl");
  facts.dataset.capacityFacts = "";
  appendProviderFact(
    facts,
    "Window",
    typeof window?.limit_window_seconds === "number"
      ? formatWindowShort(window.limit_window_seconds * 1000)
      : "Not reported"
  );
  appendProviderFact(facts, "Reset", formatCapacityTimestamp(window?.reset_at_ms));
  if (observedAtMs !== undefined) appendProviderFact(facts, "Observed", formatCapacityTimestamp(observedAtMs));
  card.append(title, usage, facts);
  container.appendChild(card);
};

const geminiQuotaAmount = new Intl.NumberFormat(undefined, { maximumSignificantDigits: 17 });
const geminiQuotaAge = new Intl.RelativeTimeFormat(undefined, { numeric: "auto" });
const formatGeminiQuotaAge = (ms) => {
  if (ms < 1_000) return "just now";
  if (ms >= 86_400_000) return geminiQuotaAge.format(-Math.floor(ms / 86_400_000), "day");
  if (ms >= 3_600_000) return geminiQuotaAge.format(-Math.floor(ms / 3_600_000), "hour");
  if (ms >= 60_000) return geminiQuotaAge.format(-Math.floor(ms / 60_000), "minute");
  return geminiQuotaAge.format(-Math.floor(ms / 1000), "second");
};

const renderGeminiQuotaBucket = ([id, bucket], snapshot) => {
  const card = document.createElement("section");
  card.dataset.capacityWindow = "";
  const title = document.createElement("h4");
  title.textContent = id;
  const percent = typeof bucket.remaining_fraction === "number" ? bucket.remaining_fraction * 100 : null;
  const amount = typeof bucket.remaining_amount === "number" ? geminiQuotaAmount.format(bucket.remaining_amount) : null;
  const usage = renderCapacityUsage(id, percent, {
    text: amount === null ? undefined : `${amount} remaining`,
    showProgress: percent !== null,
  });
  const facts = document.createElement("dl");
  facts.dataset.capacityFacts = "";
  const reset =
    typeof bucket.reset_in_seconds === "number"
      ? snapshot.observed_at_ms + bucket.reset_in_seconds * 1000
      : Date.parse(bucket.reset_time);
  const passed = reset <= snapshot.observed_at_ms + snapshot.age_ms;
  appendProviderFact(facts, "Reset", `${formatCapacityTimestamp(reset)}${passed ? " · passed" : ""}`);
  if (amount !== null) appendProviderFact(facts, "Unit", "Not reported");
  if (bucket.disabled === true) appendProviderFact(facts, "State", "Disabled");
  card.append(title, usage, facts);
  return card;
};

const renderGeminiQuota = (snapshot) => {
  if (latestSubscriptions && subscriptionAccounts("gemini").length === 0) {
    geminiQuotaCard.hidden = true;
    geminiQuotaRefresh.hidden = true;
    geminiQuotaStatus.hidden = true;
    geminiQuotaStatus.textContent = "";
    geminiQuotaDetails.textContent = "";
    geminiQuotaBuckets.replaceChildren();
    return;
  }
  const observed = snapshot?.status === "observed";
  const buckets = observed ? Object.entries(snapshot.quota) : [];
  const refreshSupported = snapshot?.refresh_supported === true;
  const age = typeof snapshot?.age_ms === "number" ? `Observed ${formatGeminiQuotaAge(snapshot.age_ms)}` : "";
  const ageSuffix = age ? ` · ${age}` : "";
  geminiQuotaCard.hidden = buckets.length === 0 && !refreshSupported;
  geminiQuotaRefresh.hidden = !refreshSupported;
  geminiQuotaStatus.hidden = !geminiQuotaCard.hidden || snapshot === null;
  geminiQuotaStatus.textContent = "";
  geminiQuotaDetails.textContent = "";
  geminiQuotaBuckets.replaceChildren();
  if (buckets.length === 0) {
    const message =
      {
        missing: "No local Gemini subscription snapshot",
        signed_out: "Gemini subscription has no usable account",
        invalid_event: "Latest Gemini subscription observation was invalid",
        observed: "Gemini subscription reported no quota buckets",
      }[snapshot?.status] ?? "Local Gemini subscription snapshot unavailable";
    if (geminiQuotaCard.hidden) {
      if (snapshot !== null) geminiQuotaStatus.textContent = `Gemini subscription · ${message}${ageSuffix}`;
    } else {
      setBadge(geminiQuotaBadge, "unknown", message);
      geminiQuotaDetails.textContent = `Antigravity subscription · ${message}${ageSuffix}`;
    }
    return;
  }
  const stale = snapshot.age_ms >= 300_000;
  setBadge(geminiQuotaBadge, stale ? "unknown" : "ok", stale ? "Stale observation" : "Local observation");
  const planTier =
    typeof snapshot.plan_tier === "string" &&
    snapshot.plan_tier.trim() &&
    snapshot.plan_tier.trim().toLowerCase() !== "antigravity subscription"
      ? snapshot.plan_tier.trim()
      : "";
  geminiQuotaDetails.textContent = [planTier, age, formatCapacityTimestamp(snapshot.observed_at_ms)]
    .filter(Boolean)
    .join(" · ");
  geminiQuotaBuckets.append(...buckets.map((bucket) => renderGeminiQuotaBucket(bucket, snapshot)));
};

let geminiQuotaRequest = null;
const clearGeminiQuota = () => {
  geminiQuotaRequest?.abort();
  geminiQuotaRequest = null;
  geminiQuotaRefresh.disabled = false;
  renderGeminiQuota(null);
};

const loadGeminiQuota = async (options = {}) => {
  if (geminiQuotaRequest || !adminAccessState.isAdmin || !hasAdminCredential()) return;
  if (latestSubscriptions && subscriptionAccounts("gemini").length === 0) {
    renderGeminiQuota(null);
    return;
  }
  const refresh = options.refresh === true;
  const request = new AbortController();
  geminiQuotaRequest = request;
  let snapshot;
  if (refresh) {
    geminiQuotaRefresh.disabled = true;
    setBadge(geminiQuotaBadge, "unknown", "Refreshing");
  }
  try {
    const response = await fetch(apiUrl(refresh ? `${GEMINI_QUOTA_PATH}/refresh` : GEMINI_QUOTA_PATH), {
      method: refresh ? "POST" : "GET",
      cache: "no-store",
      headers: { Authorization: `Bearer ${getAdminToken()}` },
      signal: AbortSignal.any([request.signal, AbortSignal.timeout(15000)]),
    });
    if (response.ok) snapshot = await response.json();
    else if (refresh) {
      const body = await response.json().catch(() => null);
      toast.error?.(body?.error?.message ?? "Gemini quota refresh failed");
    }
  } catch {
    // A failed read clears the previous observation on this panel.
  }
  if (geminiQuotaRequest !== request) return;
  geminiQuotaRequest = null;
  geminiQuotaRefresh.disabled = false;
  renderGeminiQuota(snapshot ?? { status: "unavailable" });
};
geminiQuotaRefresh.addEventListener("click", () => {
  void loadGeminiQuota({ refresh: true });
});

const capacityAdditionalLimitLabel = (limit) => {
  const name = typeof limit?.limit_name === "string" ? limit.limit_name.trim() : "";
  if (name) return name;
  const feature = typeof limit?.metered_feature === "string" ? limit.metered_feature.trim() : "";
  return feature ? `Additional limit · ${feature}` : "Additional limit";
};

const renderCapacityAdditionalLimit = (container, limit) => {
  const label = capacityAdditionalLimitLabel(limit);
  const primary = limit?.windows?.primary;
  const secondary = limit?.windows?.secondary;
  if (primary) renderCapacityWindow(container, `${label} · primary window`, primary);
  if (secondary) renderCapacityWindow(container, `${label} · secondary window`, secondary);
};

const capacityProviderStatus = (source, provider) => {
  const health = provider?.health ?? provider ?? null;
  const state = provider?.configured === false ? "unconfigured" : health?.state;
  const hasState = typeof state === "string" && state.trim().length > 0;
  const quotaReachable =
    source.source === "codex" &&
    source.state === "available" &&
    health?.last_event === "reachable" &&
    health.last_status === 200 &&
    health.stale === false &&
    provider?.access_token_expired === false &&
    provider.access_token_exp_ms > Date.now();
  let badgeState = capacityBadgeState(source.state);
  if (hasState && !quotaReachable) {
    badgeState = providerBadgeState(state);
    if (source.state !== "available" && badgeState === "ok") badgeState = "unknown";
  }
  const healthLabel = quotaReachable ? "Reachable" : hasState ? providerStateLabel({ ...health, state }) : "";
  return {
    badgeState,
    label:
      healthLabel && healthLabel !== "unknown"
        ? `${healthLabel} · ${capacityStateLabel(source.state)}`
        : capacityStateLabel(source.state),
    health,
    quotaReachable,
  };
};

/**
 * Diagnostics-only credit expiry text in the viewer's local zone; null stays
 * explicit. Component options are used instead of `dateStyle`/`timeStyle`,
 * because ECMA-402 forbids combining the date-time style options with
 * `timeZoneName`: V8 throws `TypeError: Invalid option : option`, which aborted
 * the capacity list render and left the analytics panel blank.
 */
const formatCreditExpiry = (value) =>
  typeof value === "number" && Number.isFinite(value)
    ? new Date(value).toLocaleString(undefined, {
        year: "numeric",
        month: "short",
        day: "numeric",
        hour: "numeric",
        minute: "2-digit",
        timeZoneName: "short",
      })
    : "expiry unavailable";

/** A short integer-day hint for a future credit expiry; unknown values add nothing. */
const creditExpiryHint = (value, nowMs = Date.now()) => {
  if (typeof value !== "number" || !Number.isFinite(value)) return "";
  const days = Math.round((value - nowMs) / 86_400_000);
  if (days <= 0) return "(today)";
  return days === 1 ? "(in 1 day)" : "(in " + days + " days)";
};

/**
 * Diagnostics inside the existing details panel: a per-credit banked-reset
 * expiry list plus the last overage balance row. Each block appears only when
 * its endpoint returned usable data, so an unavailable upstream adds no noise.
 */
const appendCodexResetDiagnostics = (diagnostics, resetSetting, overageSetting) => {
  const credits = Array.isArray(resetSetting?.credits)
    ? [...resetSetting.credits].sort(
        (left, right) =>
          (left?.expires_at_ms ?? Number.POSITIVE_INFINITY) - (right?.expires_at_ms ?? Number.POSITIVE_INFINITY)
      )
    : null;
  if (resetSetting && (Number.isSafeInteger(resetSetting.available_count) || credits)) {
    // A real list: several credits can expire at different times, and each row
    // renders the viewer's local time plus a simple day hint.
    const block = document.createElement("section");
    block.dataset.capacityWindow = "";
    block.dataset.bankedResetDiagnostics = "";
    const label = document.createElement("h4");
    label.textContent =
      "Banked resets \u2014 " +
      (Number.isSafeInteger(resetSetting.available_count)
        ? String(resetSetting.available_count) + " available"
        : "count unavailable");
    block.appendChild(label);
    const list = document.createElement("ul");
    list.dataset.creditExpiries = "";
    const items = credits && credits.length ? credits : [null];
    const nowMs = Date.now();
    for (const credit of items) {
      const item = document.createElement("li");
      const expiresAtMs = credit?.expires_at_ms ?? null;
      const time = document.createElement("time");
      time.textContent = formatCreditExpiry(expiresAtMs);
      if (typeof expiresAtMs === "number" && Number.isFinite(expiresAtMs)) {
        time.dateTime = new Date(expiresAtMs).toISOString();
      }
      item.appendChild(time);
      const hint = creditExpiryHint(expiresAtMs, nowMs);
      if (hint) {
        const detail = document.createElement("small");
        detail.textContent = " " + hint;
        item.appendChild(detail);
      }
      list.appendChild(item);
    }
    block.appendChild(list);
    diagnostics.appendChild(block);
  }
  if (overageSetting) {
    const facts = document.createElement("dl");
    facts.dataset.capacityMeta = "";
    const overage = overageSetting.overage;
    if (!overage) {
      appendProviderFact(facts, "Overage balance", "usage unavailable");
    } else {
      const balance = typeof overage.balance === "string" && overage.balance.trim() ? overage.balance : "unavailable";
      const limit =
        overage.overage_limit_reached === true
          ? "reached"
          : overage.overage_limit_reached === false
            ? "not reached"
            : "unknown";
      appendProviderFact(facts, "Overage balance", balance + " \u2014 limit " + limit);
    }
    diagnostics.appendChild(facts);
  }
};

const appendCapacitySourceMeta = (row, source, provider = null) => {
  const facts = document.createElement("dl");
  facts.dataset.capacityMeta = "";
  appendProviderFact(facts, "Observed", formatCapacityTimestamp(source.source_observed_at_ms));
  appendProviderFact(facts, "Snapshot", formatCapacityTimestamp(source.snapshot_at_ms));
  if (source.source === "codex") {
    const health = provider?.health ?? {};
    appendProviderFact(facts, "Last response", formatDate(health.last_observed_at_ms));
    appendProviderFact(
      facts,
      "HTTP status",
      typeof health.last_status === "number" ? String(health.last_status) : "Not observed"
    );
    appendProviderFact(facts, "Token expires", formatDate(provider?.access_token_exp_ms));
    appendProviderFact(
      facts,
      "Last refresh attempt",
      health.last_refresh_succeeded === true
        ? `Succeeded · ${formatDate(health.last_refresh_at_ms)}`
        : health.last_refresh_succeeded === false
          ? `Failed · ${formatDate(health.last_refresh_at_ms)}${
              capacityProviderStatus(source, provider).quotaReachable ? " · Quota reads currently succeed" : ""
            }`
          : "Not observed"
    );
  } else if (source.source === "claude_code") {
    appendProviderFact(facts, "Local account", source.account_id ?? "Legacy singleton");
    appendProviderFact(facts, "Credential cohort", source.account_cohort_id ?? "Not recorded");
    appendProviderFact(
      facts,
      "Active subscription",
      typeof provider?.active === "boolean" ? (provider.active ? "Yes" : "No") : "Unknown"
    );
    appendProviderFact(facts, "Credential", claudeCapacityCredentialLabel(source));
    appendProviderFact(facts, "Credential source", claudeCredentialSourceLabel(provider?.credential?.source));
    appendProviderFact(facts, "Credential hint", provider?.credential?.hint ?? "Not configured");
    appendProviderFact(facts, "Credential updated", formatDate(provider?.credential?.updated_at_ms));
    appendProviderFact(facts, "Workspace", source.workspace_id ?? "Not selected");
    appendProviderFact(facts, "Workspace source", provider?.workspace?.source ?? "Not selected");
    appendProviderFact(facts, "Workspace name", provider?.workspace?.name ?? "Not named");
    appendProviderFact(
      facts,
      "Workspace verified",
      provider?.workspace?.last_error ?? formatDate(provider?.workspace?.verified_at_ms)
    );
    appendProviderFact(
      facts,
      "Provider switch",
      provider?.enabled === true ? "On" : provider?.enabled === false ? "Off" : "Unknown"
    );
    appendProviderFact(
      facts,
      "Principal allowlist",
      provider?.principal_allowlist_configured === true
        ? "Configured"
        : provider?.principal_allowlist_configured === false
          ? "Empty"
          : "Unknown"
    );
    const health = provider?.health;
    appendProviderFact(
      facts,
      "Inference",
      health ? `${health.state ?? "unknown"}${health.stale ? " · stale" : ""}` : "Not observed"
    );
    appendProviderFact(facts, "Last response", formatDate(health?.last_observed_at_ms));
    appendProviderFact(facts, "Last event", health?.last_event ?? "Not observed");
    appendProviderFact(facts, "Blocked until", formatCapacityTimestamp(source.blocked_until_ms, "Not blocked"));
    appendProviderFact(facts, "Cooldown until", formatCapacityTimestamp(source.cooldown_until_ms, "No cooldown"));
    appendProviderFact(facts, "Quota source", "Claude response headers");
    appendProviderFact(
      facts,
      "Last upstream error",
      source.last_error
        ? `${source.last_error.kind}${
            typeof source.last_error.status === "number" ? ` · ${source.last_error.status}` : ""
          } · ${formatDate(source.last_error.at_ms)}${source.last_error.message ? ` — ${source.last_error.message}` : ""}`
        : "None recorded"
    );
    const standard = Array.isArray(source.standard) ? source.standard : [];
    if (standard.length) {
      const limits = standard
        .map((entry) => {
          const limit = typeof entry.limit === "number" ? formatNumber(entry.limit) : "unlimited";
          const remaining = typeof entry.remaining === "number" ? formatNumber(entry.remaining) : "unreported";
          return `${entry.family}: ${remaining} of ${limit}`;
        })
        .join(" · ");
      appendProviderFact(facts, "API-key limits", limits);
    }
  } else if (source.source === "metered") {
    const status = capacityProviderStatus(source, provider);
    appendProviderFact(facts, "Inference", status.health ? providerStateLabel(status.health) : "Not observed");
    appendProviderFact(facts, "Last response", formatDate(status.health?.last_observed_at_ms));
    appendProviderFact(facts, "Cache", source.wallet?.cache_state ?? provider?.quota?.cache_state ?? "Unavailable");
  }
  const details = document.createElement("details");
  details.dataset.providerDetails = "";
  const summary = document.createElement("summary");
  summary.textContent = "Diagnostics";
  details.append(summary, facts);
  row.appendChild(details);
};

let codexResetSettings = [];
let codexProviderSettingsLoadedAt = 0;
let codexResetSettingsRevision = 0;
const codexResetSaving = new Set();
let codexResetSettingsTarget = "";
let codexResetSettingsToken = "";
let codexOverageSettings = [];
let codexOverageSettingsRevision = 0;
const codexOverageSaving = new Set();
let codexOverageSettingsTarget = "";
let codexOverageSettingsToken = "";
const refreshResetPanels = () => Promise.all([loadProviders(), loadProviderCapacity()]);
const renderCodexCapacitySource = (source, provider = null) => {
  // The capacity list is a role="list" container, and aria-allowed-role rejects listitem on article.
  const row = document.createElement("div");
  row.dataset.capacitySource = "codex";
  row.dataset.state = source.state;
  row.setAttribute("role", "listitem");

  const header = document.createElement("header");
  const title = document.createElement("h3");
  title.textContent =
    typeof source.label === "string" && source.label.trim() ? source.label.trim() : `Codex account ${source.slot}`;
  const badge = document.createElement("span");
  badge.dataset.badge = "";
  const status = capacityProviderStatus(source, provider);
  setBadge(badge, status.badgeState, status.label);
  header.append(title, badge);
  const setting =
    codexResetSettingsTarget === apiUrl("/admin/providers") && codexResetSettingsToken === getAdminToken()
      ? codexResetSettings.find(
          (entry) => entry.account_cohort_id === source.account_cohort_id && entry.slot === source.slot
        )
      : null;
  const label = document.createElement("label");
  label.dataset.check = "";
  const copy = document.createElement("span");
  const count = setting?.available_count;
  copy.textContent = "Automatic resets";
  const countLabel = document.createElement("small");
  countLabel.textContent = Number.isSafeInteger(count) && count >= 0 ? count + " available" : "Count unavailable";
  const input = document.createElement("input");
  input.type = "checkbox";
  input.setAttribute("role", "switch");
  input.setAttribute("aria-label", "Automatic resets for " + title.textContent);
  input.checked = setting?.enabled === true;
  input.disabled = !setting || codexResetSaving.has(setting.account_id_hash);
  label.append(copy, input, countLabel);
  header.append(label);
  appendManualResetControl(header, setting, title.textContent, apiUrl, getAdminToken, refreshResetPanels);
  input.addEventListener("change", async () => {
    if (!setting) return;
    const target = apiUrl("/admin/providers");
    const token = getAdminToken();
    const enabled = input.checked;
    input.disabled = true;
    codexResetSaving.add(setting.account_id_hash);
    codexResetSettingsRevision++;
    try {
      const response = await fetch(apiUrl("/admin/providers/codex/banked-resets"), {
        method: "PATCH",
        headers: { Authorization: "Bearer " + token, "Content-Type": "application/json" },
        body: JSON.stringify({ account_id_hash: setting.account_id_hash, enabled }),
      });
      const data = await response.json().catch(() => null);
      if (!response.ok) throw new Error(data?.error?.message || "Could not save banked resets setting");
      if (target !== apiUrl("/admin/providers") || token !== getAdminToken()) return;
      setting.enabled = data.enabled;
      for (const entry of codexResetSettings) {
        if (entry.account_id_hash === setting.account_id_hash) entry.enabled = data.enabled;
      }
    } catch (error) {
      if (target === apiUrl("/admin/providers") && token === getAdminToken()) {
        input.checked = setting.enabled;
        toast.error("Save failed", { description: error.message });
      }
    } finally {
      codexResetSaving.delete(setting.account_id_hash);
      codexResetSettingsRevision++;
      if (latestProviderCapacityChartState?.sources) {
        renderProviderCapacityList(
          latestProviderCapacityChartState.sources,
          latestProviderCapacityChartState.claude,
          latestProviderCapacityChartState.claudeAccounts
        );
      }
      input.disabled = false;
      if (target === apiUrl("/admin/providers") && token === getAdminToken()) void loadProviders();
    }
  });

  const overageSetting =
    codexOverageSettingsTarget === apiUrl("/admin/providers") && codexOverageSettingsToken === getAdminToken()
      ? codexOverageSettings.find(
          (entry) => entry.account_cohort_id === source.account_cohort_id && entry.slot === source.slot
        )
      : null;
  const overageLabel = document.createElement("label");
  overageLabel.dataset.check = "";
  const overageCopy = document.createElement("span");
  overageCopy.textContent = "Allow overage spending";
  const overageState = document.createElement("small");
  const applyOverageState = (allow) => {
    overageState.textContent = allow ? "true" : "false";
  };
  applyOverageState(overageSetting?.allow === true);
  const overageInput = document.createElement("input");
  overageInput.type = "checkbox";
  overageInput.setAttribute("role", "switch");
  overageInput.setAttribute("aria-label", "Allow overage spending for " + title.textContent);
  overageInput.checked = overageSetting?.allow === true;
  overageInput.disabled = !overageSetting || codexOverageSaving.has(overageSetting.account_id_hash);
  overageLabel.append(overageCopy, overageInput, overageState);
  header.append(overageLabel);
  overageInput.addEventListener("change", async () => {
    if (!overageSetting) return;
    const target = apiUrl("/admin/providers");
    const token = getAdminToken();
    const allow = overageInput.checked;
    overageInput.disabled = true;
    codexOverageSaving.add(overageSetting.account_id_hash);
    codexOverageSettingsRevision++;
    try {
      const response = await fetch(apiUrl("/admin/providers/codex/overage-usage"), {
        method: "PATCH",
        headers: { Authorization: "Bearer " + token, "Content-Type": "application/json" },
        body: JSON.stringify({ account_id_hash: overageSetting.account_id_hash, allow }),
      });
      const data = await response.json().catch(() => null);
      if (!response.ok) throw new Error(data?.error?.message || "Could not save overage usage setting");
      if (target !== apiUrl("/admin/providers") || token !== getAdminToken()) return;
      overageSetting.allow = data.allow;
      for (const entry of codexOverageSettings) {
        if (entry.account_id_hash === overageSetting.account_id_hash) entry.allow = data.allow;
      }
      applyOverageState(data.allow);
    } catch (error) {
      if (target === apiUrl("/admin/providers") && token === getAdminToken()) {
        overageInput.checked = overageSetting.allow;
        applyOverageState(overageSetting.allow);
        toast.error("Save failed", { description: error.message });
      }
    } finally {
      codexOverageSaving.delete(overageSetting.account_id_hash);
      codexOverageSettingsRevision++;
      if (latestProviderCapacityChartState?.sources) {
        renderProviderCapacityList(
          latestProviderCapacityChartState.sources,
          latestProviderCapacityChartState.claude,
          latestProviderCapacityChartState.claudeAccounts
        );
      }
      overageInput.disabled = false;
      if (target === apiUrl("/admin/providers") && token === getAdminToken()) void loadProviders();
    }
  });

  const windows = document.createElement("div");
  windows.dataset.capacityWindows = "";
  renderCapacityWindow(windows, "Primary window", source.windows?.primary);
  if (source.windows?.secondary) renderCapacityWindow(windows, "Secondary window", source.windows.secondary);
  const additionalLimits = Array.isArray(source.additional_rate_limits) ? source.additional_rate_limits : [];
  row.append(header, windows);
  appendCapacitySourceMeta(row, source, provider);
  const diagnostics = row.querySelector("details");
  for (const limit of additionalLimits) renderCapacityAdditionalLimit(diagnostics, limit);
  appendCodexResetDiagnostics(diagnostics, setting, overageSetting);
  return row;
};

const providerForCodexSlot = (slot) => {
  const accounts = Array.isArray(latestProviderHealth?.codex?.accounts) ? latestProviderHealth.codex.accounts : [];
  return accounts.find((account) => String(account?.slot) === String(slot)) ?? null;
};

const claudeCapacityCredentialLabel = (source) => {
  if (source.credential_kind === "api_key") return "Console API key";
  if (source.credential_kind === "oauth") return "OAuth / setup token";
  return "Not configured";
};

const claudeCapacityWindowForDisplay = (window) => {
  if (!window) return null;
  return {
    used_percent: window.used_percent,
    reset_at_ms: window.reset_at_ms,
  };
};

/**
 * The Claude subscription row keeps the Codex layout with a last-observed
 * badge, the response-header windows as remaining capacity, and the
 * diagnostics the tier itself recorded (credential direction, workspace,
 * guards, last upstream outcome, and Console API-key limits when present).
 */
const renderClaudeCapacitySource = (source) => {
  const row = document.createElement("div");
  row.dataset.capacitySource = "claude_code";
  row.dataset.state = source.state;
  if (typeof source.account_id === "string") row.dataset.capacityAccountId = source.account_id;
  row.setAttribute("role", "listitem");

  const account = typeof source.account_id === "string" ? subscriptionAccountById("claude_code", source.account_id) : null;
  const legacyAccount = Array.isArray(latestClaudeAdminState?.accounts)
    ? latestClaudeAdminState.accounts.find((entry) => entry.account_id === source.account_id)
    : null;
  const provider = account
    ? {
        ...account,
        enabled: latestClaudeAdminState?.enabled,
        principal_allowlist_configured: latestClaudeAdminState?.principal_allowlist_configured,
        credential: legacyAccount?.credential,
        workspace: legacyAccount?.workspace,
      }
    : source.account_id
      ? null
      : (latestClaudeAdminState ?? latestProviderHealth?.claude_code);

  const header = document.createElement("header");
  const title = document.createElement("h3");
  title.textContent =
    typeof source.label === "string" && source.label.trim() ? source.label.trim() : "Claude subscription";
  if (source.account_id)
    title.textContent += ` · ${account?.label || source.account_id.slice(0, 8)}${account?.active ? " · Active" : ""}`;
  const badge = document.createElement("span");
  badge.dataset.badge = "";
  const observed = typeof source.source_observed_at_ms === "number" && Number.isFinite(source.source_observed_at_ms);
  const label =
    source.state === "unavailable"
      ? capacityStateLabel(source.state)
      : !observed
        ? "Awaiting response headers"
        : source.state === "stale"
          ? "Last observed · stale"
          : "Last observed";
  setBadge(badge, observed || source.state === "unavailable" ? capacityBadgeState(source.state) : "unknown", label);
  header.append(title, badge);
  row.append(header);

  const windows = document.createElement("div");
  windows.dataset.capacityWindows = "";
  renderCapacityWindow(
    windows,
    "5-hour window",
    claudeCapacityWindowForDisplay(source.windows?.five_hour),
    source.windows?.five_hour?.observed_at_ms ?? null
  );
  renderCapacityWindow(
    windows,
    "Weekly window",
    claudeCapacityWindowForDisplay(source.windows?.seven_day),
    source.windows?.seven_day?.observed_at_ms ?? null
  );
  row.append(windows);

  appendCapacitySourceMeta(row, source, provider);
  return row;
};

const claudeCapacitySourcesForDisplay = (claude, claudeAccounts) =>
  (Array.isArray(claudeAccounts) ? claudeAccounts : [claude]).filter(
    (source) =>
      source &&
      typeof source === "object" &&
      source.source === "claude_code" &&
      source.failure_kind !== "not_configured"
  );

const codexCapacitySourcesForDisplay = (rawSources) =>
  (Array.isArray(rawSources) ? rawSources : []).filter(
    (source) => source && source.source === "codex" && source.failure_kind !== "not_configured"
  );

const renderCodexCapacityEmptyState = () => {
  const empty = document.createElement("p");
  empty.dataset.capacityEmpty = "codex";
  empty.setAttribute("role", "listitem");
  empty.textContent = "No Codex subscriptions configured";
  return empty;
};

const renderProviderCapacityList = (sources, claude = null, claudeAccounts = null) => {
  const expanded = new Map(
    Array.from(providerCapacityList.children, (row) => [
      row.dataset.capacityKey,
      row.querySelector("details")?.open === true,
    ])
  );
  providerCapacityList.replaceChildren();
  if (!Array.isArray(sources) || sources.length === 0) providerCapacityList.append(renderCodexCapacityEmptyState());
  else {
    for (const source of sources) {
      const row = renderCodexCapacitySource(source, providerForCodexSlot(source.slot));
      row.dataset.capacityKey = `codex:${source.slot}:${source.account_cohort_id ?? "unknown"}`;
      providerCapacityList.appendChild(row);
    }
  }
  for (const source of claudeCapacitySourcesForDisplay(claude, claudeAccounts)) {
    const row = renderClaudeCapacitySource(source);
    row.dataset.capacityKey = `claude_code:${source.account_id ?? "legacy"}`;
    providerCapacityList.appendChild(row);
  }
  for (const row of providerCapacityList.children) {
    const details = row.querySelector("details");
    if (details) details.open = expanded.get(row.dataset.capacityKey) === true;
  }
};

const CAPACITY_CHART_SVG_NS = "http://www.w3.org/2000/svg";
const CAPACITY_CHART_MIN_DAYS = 7;
const CAPACITY_CHART_MAX_DAYS = 14;
const CAPACITY_CHART_MIN_WIDTH_PX = 980;
const CAPACITY_CHART_PIXELS_PER_DAY = 150;
const CAPACITY_CHART_DAY_MS = 24 * 60 * 60 * 1_000;
const CAPACITY_CHART_HOUR_MS = 60 * 60 * 1_000;
const CAPACITY_CHART_MINUTE_MS = 60 * 1_000;
const CAPACITY_CHART_PLOT_HEIGHT = 100;
const CAPACITY_CHART_PLOT_LEFT = 48;
const CAPACITY_CHART_PLOT_TOP = 24;
const CAPACITY_CHART_PLOT_RIGHT = 12;
const CAPACITY_CHART_PLOT_BOTTOM = 56;
const CAPACITY_CHART_BUCKET_MS = 15 * CAPACITY_CHART_MINUTE_MS;
const CAPACITY_CHART_MAX_PIXELS_PER_PERCENT = 2;
const CAPACITY_CHART_MEDIUM_PIXELS_PER_PERCENT = 1.5;
const CAPACITY_CHART_MIN_PIXELS_PER_PERCENT = 1;
const CAPACITY_CHART_VIEWPORT_GAP_PX = 16;
const CAPACITY_CHART_FIGURE_OVERHEAD_PX = 48;
const CAPACITY_CHART_RESET_BAND_WIDTH_PX = 18;
const CAPACITY_CHART_RESET_MIN_GAIN_PERCENTAGE_POINTS = 25;
const CAPACITY_CHART_OPTIMAL_WEEK_MS = 7 * CAPACITY_CHART_DAY_MS;
const CAPACITY_CHART_DAY_FORMATTER = new Intl.DateTimeFormat(undefined, {
  weekday: "short",
  month: "short",
  day: "numeric",
});
const CAPACITY_CHART_DATE_TIME_FORMATTER = new Intl.DateTimeFormat(undefined, {
  month: "short",
  day: "numeric",
  hour: "numeric",
  minute: "2-digit",
});
const CAPACITY_CHART_SERIES = [{ key: "available-capacity", label: "Codex capacity", source: "aggregate" }];
const CLAUDE_CAPACITY_CHART_SERIES = [
  { key: "claude-five-hour", label: "Claude 5-hour", window: "five_hour" },
  { key: "claude-seven-day", label: "Claude weekly", window: "seven_day" },
];
const isClaudeHeaderCapacityPoint = (point) =>
  point !== null &&
  typeof point === "object" &&
  (point.source === "response_headers" || (point.source === undefined && !point.usage_snapshot));
const claudeCapacityChartSeries = (snapshot, accountId) => {
  const series = new Map();
  const add = (point) => {
    if (point?.account_id !== accountId) return;
    for (const entry of CLAUDE_CAPACITY_CHART_SERIES)
      if (point.windows?.[entry.window]) series.set(entry.window, entry);
  };
  for (const point of snapshot?.claude_history?.points ?? []) if (isClaudeHeaderCapacityPoint(point)) add(point);
  for (const row of snapshot?.claude_accounts ?? [snapshot?.claude]) add(row);
  return Array.from(series.values());
};
/** Raw observed points only: never reuse a live value at browser-now. */
const claudeCapacityChartPoints = (view, accountId, windowId, interval) => {
  const samples = (Array.isArray(view?.points) ? view.points : [])
    .filter((point) => point?.account_id === accountId && isClaudeHeaderCapacityPoint(point))
    .sort(
      (left, right) =>
        (left.source_observed_at_ms ?? left.sampled_at_ms) - (right.source_observed_at_ms ?? right.sampled_at_ms)
    );
  const points = [];
  let previous = null;
  for (const sample of samples) {
    const window = sample.windows?.[windowId];
    const observedAt = window?.observed_at_ms;
    if (
      typeof observedAt !== "number" ||
      !Number.isFinite(observedAt) ||
      typeof window?.used_percent !== "number" ||
      !Number.isFinite(window.used_percent) ||
      observedAt < interval.startAtMs ||
      observedAt > interval.resetAtMs
    ) {
      points.push(null);
      previous = null;
      continue;
    }
    const boundary =
      !previous ||
      sample.account_cohort_id !== previous.sample.account_cohort_id ||
      sample.credential_kind !== previous.sample.credential_kind ||
      sample.workspace_id !== previous.sample.workspace_id ||
      window.reset_at_ms === null ||
      window.reset_at_ms !== previous.window.reset_at_ms ||
      observedAt <= previous.observedAt ||
      observedAt - previous.observedAt > (view.stale_after_ms ?? 30 * 60_000) ||
      sample.bucket_start_at_ms - previous.sample.bucket_start_at_ms > CAPACITY_CHART_BUCKET_MS ||
      sample.state === "unavailable" ||
      previous.sample.state === "unavailable";
    if (boundary) points.push(null);
    points.push({
      elapsedPercent: clampCapacityChartPercent(((observedAt - interval.startAtMs) / interval.durationMs) * 100),
      remainingPercent: clampCapacityChartPercent(100 - window.used_percent),
      sample,
      window,
      observedAt,
    });
    previous = { sample, window, observedAt };
  }
  return points;
};

const claudeHistoryAccountId = (snapshot) => {
  // The capacity snapshot's compatibility row is the exact current active account.
  const active = snapshot?.claude;
  if (active !== undefined) {
    if (typeof active?.account_id !== "string" || !active.account_id) return "";
    return !Array.isArray(snapshot.claude_accounts) ||
      snapshot.claude_accounts.some(
        (account) => account.account_id === active.account_id && account.account_cohort_id === active.account_cohort_id
      )
      ? active.account_id
      : "";
  }
  const claudeProvider = subscriptionProviderData("claude_code");
  const account =
    subscriptionAccounts("claude_code").find((entry) => entry.active === true) ??
    subscriptionAccounts("claude_code").find((entry) => entry.account_hash === claudeProvider?.active_account_hash);
  if (!account) return "";
  const legacyAccount = Array.isArray(latestClaudeAdminState?.accounts)
    ? latestClaudeAdminState.accounts.find((entry) => entry.account_id === account.account_id)
    : null;
  if (!legacyAccount) return "";
  return !Array.isArray(snapshot?.claude_accounts) ||
    snapshot.claude_accounts.some(
      (entry) =>
        entry.account_id === account.account_id && entry.account_cohort_id === legacyAccount.account_cohort_id
    )
    ? account.account_id
    : "";
};

const renderClaudeHistoryPaths = (svg, snapshot, interval, plot) => {
  const accountId = claudeHistoryAccountId(snapshot);
  for (const series of claudeCapacityChartSeries(snapshot, accountId)) {
    const points = claudeCapacityChartPoints(snapshot?.claude_history, accountId, series.window, interval);
    const path = capacityChartSvgElement("path", {
      d: capacityChartPath(points, plot, { anchorStart: false, anchorEnd: false }),
      fill: "none",
      role: "img",
      "aria-label": `${series.label}, observed remaining capacity, gaps are unknown`,
      stroke: "currentColor",
    });
    path.dataset.capacitySeries = series.key;
    svg.appendChild(path);
    for (const point of points.filter(Boolean).slice(-200)) {
      const circle = capacityChartSvgElement("circle", {
        cx: plot.left + (point.elapsedPercent / 100) * plot.width,
        cy: plot.top + ((100 - point.remainingPercent) / 100) * plot.height,
        r: 2,
      });
      circle.setAttribute("fill", "currentColor");
      circle.dataset.capacityClaudePoint = series.key;
      const title = capacityChartSvgElement("title");
      title.textContent = `${series.label} · ${quotaPercentFormatter.format(point.remainingPercent)}% remaining · ${point.sample.account_id} · cohort ${point.sample.account_cohort_id} · ${point.sample.usage_snapshot ? "usage" : "headers"} observed ${formatCapacityTimestamp(point.observedAt)} · sampled ${formatCapacityTimestamp(point.sample.sampled_at_ms)} · ${point.sample.state} · reset ${formatCapacityTimestamp(point.window.reset_at_ms)}`;
      circle.appendChild(title);
      svg.appendChild(circle);
    }
  }
};

const claudeHistorySummary = (snapshot, nowMs) => {
  const view = snapshot?.claude_history;
  if (!view || view.scan !== "ok") return "Claude history unavailable; no capacity inferred.";
  const accountId = claudeHistoryAccountId(snapshot);
  const points = (Array.isArray(view.points) ? view.points : []).filter(
    (point) => point.account_id === accountId && isClaudeHeaderCapacityPoint(point)
  );
  if (!points.length)
    return `Waiting for Claude quota observations. Missing history is not backfilled.${view.truncated ? " History is incomplete." : ""}`;
  const times = points
    .map((point) => point.source_observed_at_ms)
    .filter((time) => typeof time === "number" && Number.isFinite(time));
  const last = times.length ? Math.max(...times) : null;
  return `Claude: ${points.length} observation${points.length === 1 ? "" : "s"} · last observed ${formatCapacityTimestamp(last)}${last === null ? " · observation time unknown" : nowMs - last > view.stale_after_ms ? " · stale" : ""}${view.truncated ? " · history incomplete" : ""}. Times are when the gateway received response headers; gaps are not interpolated.`;
};

const capacityChartFailureIsDowntime = (source) =>
  source?.source === "codex" &&
  source?.state === "unavailable" &&
  (source.failure_kind === "upstream_error" || source.failure_kind === "unreachable") &&
  (source.failure_kind === "unreachable" ||
    (typeof source.failure_status === "number" &&
      Number.isFinite(source.failure_status) &&
      source.failure_status >= 500 &&
      source.failure_status <= 599));

const capacityChartSampleIsDowntime = (sample) => {
  if (!Array.isArray(sample?.sources)) return false;
  const codexSources = sample.sources.filter((source) => source?.source === "codex");
  const configuredCodexSources = codexSources.filter((source) => source?.failure_kind !== "not_configured");
  // A single failed account is still provider-side degradation. Do not let a
  // healthy sibling account hide the outage: the aggregate white path should
  // break for this sample and the red bridge should connect the surrounding
  // observed values.
  return configuredCodexSources.length > 0 && configuredCodexSources.some(capacityChartFailureIsDowntime);
};

const capacityChartDowntimeEventIsDowntime = (event) => {
  if (event?.provider !== "openai") return false;
  if (event.failure_kind === "unreachable") return true;
  return (
    event.failure_kind === "upstream_error" &&
    typeof event.status === "number" &&
    Number.isFinite(event.status) &&
    event.status >= 500 &&
    event.status <= 599
  );
};

const capacityChartDowntimeEventTimes = (events, displayInterval) =>
  (Array.isArray(events) ? events : [])
    .filter(
      (event) =>
        capacityChartDowntimeEventIsDowntime(event) &&
        typeof event.observed_at_ms === "number" &&
        Number.isFinite(event.observed_at_ms) &&
        (!displayInterval ||
          (event.observed_at_ms >= displayInterval.startAtMs && event.observed_at_ms <= displayInterval.resetAtMs))
    )
    .map((event) => event.observed_at_ms)
    .sort((left, right) => left - right);

const capacityChartDowntimeEventBetween = (eventTimes, startAtMs, endAtMs) =>
  eventTimes.some((eventAtMs) => eventAtMs > startAtMs && eventAtMs <= endAtMs);

const capacityChartSampleBucketStart = (sample) => {
  if (typeof sample?.bucket_start_at_ms === "number" && Number.isFinite(sample.bucket_start_at_ms)) {
    return sample.bucket_start_at_ms;
  }
  const sampledAtMs = typeof sample?.sampled_at_ms === "number" ? sample.sampled_at_ms : sample?.sampledAtMs;
  if (typeof sampledAtMs === "number" && Number.isFinite(sampledAtMs)) {
    return Math.floor(sampledAtMs / CAPACITY_CHART_BUCKET_MS) * CAPACITY_CHART_BUCKET_MS;
  }
  return null;
};

const capacityChartSampleGapBetween = (left, right) => {
  const leftBucket = capacityChartSampleBucketStart(left);
  const rightBucket = capacityChartSampleBucketStart(right);
  return (
    typeof leftBucket === "number" &&
    typeof rightBucket === "number" &&
    rightBucket - leftBucket > CAPACITY_CHART_BUCKET_MS
  );
};

const capacityChartSvgElement = (name, attributes = {}) => {
  const element = document.createElementNS(CAPACITY_CHART_SVG_NS, name);
  for (const [attribute, value] of Object.entries(attributes)) element.setAttribute(attribute, String(value));
  return element;
};

const clampCapacityChartPercent = (value) => Math.max(0, Math.min(100, value));

const capacityChartTickConfig = (chartWindow, plotWidth = Number.POSITIVE_INFINITY) => {
  const maxTickCount =
    Number.isFinite(plotWidth) && plotWidth > 0 ? Math.max(1, Math.floor(plotWidth / 96)) : CAPACITY_CHART_MAX_DAYS;
  const durationDays = chartWindow.durationMs / CAPACITY_CHART_DAY_MS;
  if (durationDays < 1) {
    return {
      count: Math.max(1, Math.min(8, maxTickCount, Math.ceil(chartWindow.durationMs / (3 * CAPACITY_CHART_HOUR_MS)))),
      formatter: CAPACITY_CHART_DATE_TIME_FORMATTER,
    };
  }
  return {
    count: Math.max(1, Math.min(CAPACITY_CHART_MAX_DAYS, maxTickCount, Math.ceil(durationDays))),
    formatter: CAPACITY_CHART_DAY_FORMATTER,
  };
};

const capacityChartIntervalLabel = (durationMs) => {
  const minutes = Math.max(1, Math.ceil(durationMs / CAPACITY_CHART_MINUTE_MS));
  if (minutes < 60) return `${minutes} minute${minutes === 1 ? "" : "s"}`;
  const hours = Math.max(1, Math.ceil(minutes / 60));
  if (hours < 24) return `${hours} hour${hours === 1 ? "" : "s"}`;
  const days = Math.max(1, Math.ceil(hours / 24));
  return `${days} day${days === 1 ? "" : "s"}`;
};

const capacityChartWindow = (window) => {
  const durationSeconds = window?.limit_window_seconds;
  const resetAtMs = window?.reset_at_ms;
  if (
    typeof durationSeconds !== "number" ||
    !Number.isFinite(durationSeconds) ||
    durationSeconds <= 0 ||
    typeof resetAtMs !== "number" ||
    !Number.isFinite(resetAtMs)
  )
    return null;
  const durationMs = durationSeconds * 1_000;
  const startAtMs = resetAtMs - durationMs;
  if (!Number.isFinite(durationMs) || !Number.isFinite(startAtMs)) return null;
  return { startAtMs, resetAtMs, durationMs };
};

const capacityChartViewportWidth = () => {
  const chartStyles = getComputedStyle(providerCapacityChart);
  const horizontalPadding =
    (Number.parseFloat(chartStyles.paddingLeft) || 0) + (Number.parseFloat(chartStyles.paddingRight) || 0);
  const width = providerCapacityChart.getBoundingClientRect().width - horizontalPadding;
  return Number.isFinite(width) && width > 0
    ? Math.max(CAPACITY_CHART_PLOT_LEFT + CAPACITY_CHART_PLOT_RIGHT + 1, width)
    : 740;
};

const capacityChartIntrinsicWidth = (displayWindow) =>
  Math.max(
    capacityChartViewportWidth(),
    CAPACITY_CHART_MIN_WIDTH_PX,
    Math.ceil(
      ((displayWindow?.durationMs ?? CAPACITY_CHART_MIN_DAYS * CAPACITY_CHART_DAY_MS) / CAPACITY_CHART_DAY_MS) *
        CAPACITY_CHART_PIXELS_PER_DAY
    )
  );

const capacityChartPlotHeight = () => {
  const viewportHeight = Number.isFinite(globalThis.innerHeight) ? globalThis.innerHeight : 0;
  const availableHeight = Math.max(
    0,
    viewportHeight - CAPACITY_CHART_VIEWPORT_GAP_PX - CAPACITY_CHART_FIGURE_OVERHEAD_PX
  );
  const plotChromeHeight = CAPACITY_CHART_PLOT_TOP + CAPACITY_CHART_PLOT_BOTTOM;
  const pixelsPerPercent =
    availableHeight >= plotChromeHeight + CAPACITY_CHART_MAX_PIXELS_PER_PERCENT * 100
      ? CAPACITY_CHART_MAX_PIXELS_PER_PERCENT
      : availableHeight >= plotChromeHeight + CAPACITY_CHART_MEDIUM_PIXELS_PER_PERCENT * 100
        ? CAPACITY_CHART_MEDIUM_PIXELS_PER_PERCENT
        : CAPACITY_CHART_MIN_PIXELS_PER_PERCENT;
  return CAPACITY_CHART_PLOT_HEIGHT * pixelsPerPercent;
};

// The aggregate series blends only Codex pool window percentages; percentages
// from other quota systems must never be averaged into Codex capacity.
const capacityChartCodexAggregateRemainingPercent = (sample) => {
  const sources = Array.isArray(sample?.sources) ? sample.sources : [];
  const remaining = [];
  for (const source of sources) {
    if (source?.source !== "codex" || source?.state === "unavailable") continue;
    const usedPercent = source.windows?.primary?.used_percent;
    if (typeof usedPercent === "number" && Number.isFinite(usedPercent)) {
      remaining.push(capacityRemainingPercent(usedPercent));
    }
  }
  const reported = remaining.filter((value) => typeof value === "number" && Number.isFinite(value));
  return reported.length ? reported.reduce((total, value) => total + value, 0) / reported.length : null;
};

const capacityChartSpendPacing = (chartWindow, sources, nowMs) => {
  if (
    !chartWindow ||
    typeof chartWindow.startAtMs !== "number" ||
    !Number.isFinite(chartWindow.startAtMs) ||
    typeof chartWindow.durationMs !== "number" ||
    !Number.isFinite(chartWindow.durationMs) ||
    chartWindow.durationMs <= 0 ||
    typeof nowMs !== "number" ||
    !Number.isFinite(nowMs)
  ) {
    return {
      elapsedPercent: null,
      targetSpendPercent: null,
      targetRemainingPercent: null,
      currentSpendPercent: null,
      currentRemainingPercent: null,
      spendVariancePercent: null,
    };
  }

  const elapsedPercent = clampCapacityChartPercent(((nowMs - chartWindow.startAtMs) / chartWindow.durationMs) * 100);
  const targetRemainingPercent = clampCapacityChartPercent(100 - elapsedPercent);
  const currentRemainingPercent = capacityChartCodexAggregateRemainingPercent({ sources });
  const currentSpendPercent =
    currentRemainingPercent === null ? null : clampCapacityChartPercent(100 - currentRemainingPercent);
  return {
    elapsedPercent,
    targetSpendPercent: elapsedPercent,
    targetRemainingPercent,
    currentSpendPercent,
    currentRemainingPercent,
    spendVariancePercent: currentSpendPercent === null ? null : currentSpendPercent - elapsedPercent,
  };
};

const formatCapacitySpendDelta = (value) => {
  if (typeof value !== "number" || !Number.isFinite(value)) return "Not reported";
  if (Math.abs(value) < 0.01) return "On target";
  const direction = value > 0 ? "over target" : "under target";
  const sign = value > 0 ? "+" : "-";
  return `${sign}${quotaPercentFormatter.format(Math.abs(value))} pp ${direction}`;
};

const renderCapacitySpendSummary = (pacing, activeCycleWindow) => {
  const summary = document.createElement("aside");
  summary.dataset.capacitySpendSummary = "";
  summary.setAttribute("aria-label", "Optimal token spend pacing");

  const title = document.createElement("h4");
  title.textContent = "Optimal token spend";
  const description = document.createElement("p");
  description.textContent = "Linear pacing across the active usage period.";

  const metrics = document.createElement("dl");
  metrics.dataset.capacitySpendMetrics = "";
  const appendMetric = (label, value, detail) => {
    const item = document.createElement("div");
    const term = document.createElement("dt");
    term.textContent = label;
    const definition = document.createElement("dd");
    const primary = document.createElement("strong");
    primary.textContent = value;
    const secondary = document.createElement("small");
    secondary.textContent = detail;
    definition.append(primary, secondary);
    item.append(term, definition);
    metrics.appendChild(item);
  };

  appendMetric(
    "Target spend now",
    formatCapacityPercent(pacing.targetSpendPercent),
    `${formatCapacityPercent(pacing.targetRemainingPercent)} remaining on plan`
  );
  appendMetric(
    "Current spend",
    formatCapacityPercent(pacing.currentSpendPercent),
    `${formatCapacityPercent(pacing.currentRemainingPercent)} remaining across Codex`
  );
  appendMetric("Pacing", formatCapacitySpendDelta(pacing.spendVariancePercent), "Actual spend minus target");

  const note = document.createElement("small");
  note.dataset.capacitySpendNote = "";
  note.textContent = `100% → 0% remaining · ${capacityChartIntervalLabel(activeCycleWindow?.durationMs)}`;
  summary.append(title, description, metrics, note);
  return summary;
};

const capacityChartPoint = (sample, series, activeInterval = null, chartWindow = null) => {
  if (series.source === "aggregate") {
    const displayInterval = chartWindow ?? activeInterval;
    const sampledAtMs = sample?.sampled_at_ms;
    if (capacityChartSampleIsDowntime(sample)) return null;
    const remainingPercent = capacityChartCodexAggregateRemainingPercent(sample);
    if (
      !displayInterval ||
      typeof sampledAtMs !== "number" ||
      !Number.isFinite(sampledAtMs) ||
      sampledAtMs < displayInterval.startAtMs ||
      sampledAtMs > displayInterval.resetAtMs ||
      typeof remainingPercent !== "number" ||
      !Number.isFinite(remainingPercent)
    )
      return null;
    return {
      elapsedPercent: clampCapacityChartPercent(
        ((sampledAtMs - displayInterval.startAtMs) / displayInterval.durationMs) * 100
      ),
      remainingPercent: clampCapacityChartPercent(remainingPercent),
    };
  }
  const source = Array.isArray(sample?.sources)
    ? sample.sources.find(
        (candidate) =>
          candidate?.source === series.source && (series.source === "metered" || candidate.slot === series.slot)
      )
    : null;
  const window = series.source === "codex" ? source?.windows?.[series.windowKey] : null;
  const interval = series.source === "metered" ? chartWindow : (activeInterval ?? capacityChartWindow(window));
  const displayInterval = chartWindow ?? interval;
  const reportedPercent = series.source === "metered" ? source?.wallet?.[series.valueKey] : window?.used_percent;
  const remainingPercent = series.source === "metered" ? reportedPercent : capacityRemainingPercent(reportedPercent);
  const sampledAtMs = sample?.sampled_at_ms;
  if (
    !source ||
    source?.state === "unavailable" ||
    !interval ||
    !displayInterval ||
    typeof reportedPercent !== "number" ||
    !Number.isFinite(reportedPercent) ||
    typeof remainingPercent !== "number" ||
    !Number.isFinite(remainingPercent) ||
    typeof sampledAtMs !== "number" ||
    !Number.isFinite(sampledAtMs) ||
    sampledAtMs < displayInterval.startAtMs ||
    sampledAtMs > displayInterval.resetAtMs
  )
    return null;
  return {
    elapsedPercent: clampCapacityChartPercent(
      ((sampledAtMs - displayInterval.startAtMs) / displayInterval.durationMs) * 100
    ),
    remainingPercent: clampCapacityChartPercent(remainingPercent),
  };
};

const capacityChartResetPoint = (event, series, activeInterval = null, chartWindow = null) => {
  if (series.source !== "aggregate") return null;
  const interval = activeInterval ?? chartWindow;
  const displayInterval = chartWindow ?? interval;
  const sampledAtMs = event?.observed_at_ms;
  if (
    !interval ||
    !displayInterval ||
    typeof sampledAtMs !== "number" ||
    !Number.isFinite(sampledAtMs) ||
    sampledAtMs < displayInterval.startAtMs ||
    sampledAtMs > displayInterval.resetAtMs
  )
    return null;
  return {
    elapsedPercent: clampCapacityChartPercent(
      ((sampledAtMs - displayInterval.startAtMs) / displayInterval.durationMs) * 100
    ),
    remainingPercent: 0,
  };
};

const capacityChartSeriesPoints = (
  history,
  series,
  activeInterval,
  chartWindow,
  currentPoint,
  nowMs,
  resetEvents,
  downtimeEvents
) => {
  const eventTimes =
    series.source === "aggregate" ? capacityChartDowntimeEventTimes(downtimeEvents, chartWindow ?? activeInterval) : [];
  const runs = [];
  let run = [];
  let previousSample = null;
  const pushRun = () => {
    if (run.length) runs.push(run);
    run = [];
  };
  for (const sample of [...history].sort((left, right) => (left?.sampled_at_ms ?? 0) - (right?.sampled_at_ms ?? 0))) {
    const sampledAtMs = sample?.sampled_at_ms;
    if (
      previousSample &&
      typeof sampledAtMs === "number" &&
      (capacityChartSampleGapBetween(previousSample, sample) ||
        capacityChartDowntimeEventBetween(eventTimes, previousSample.sampled_at_ms, sampledAtMs))
    )
      pushRun();
    const point = capacityChartPoint(sample, series, activeInterval, chartWindow);
    if (!point) {
      pushRun();
      previousSample = typeof sampledAtMs === "number" ? sample : previousSample;
      continue;
    }
    run.push({ sampledAtMs, point, synthetic: false });
    previousSample = typeof sampledAtMs === "number" ? sample : previousSample;
  }
  if (
    currentPoint &&
    previousSample &&
    (capacityChartSampleGapBetween(previousSample, { sampled_at_ms: nowMs }) ||
      capacityChartDowntimeEventBetween(eventTimes, previousSample.sampled_at_ms, nowMs))
  )
    pushRun();
  if (currentPoint) run.push({ sampledAtMs: nowMs, point: currentPoint, synthetic: false });
  pushRun();

  for (const event of Array.isArray(resetEvents) ? resetEvents : []) {
    const point = capacityChartResetPoint(event, series, activeInterval, chartWindow);
    if (!point) continue;
    const sampledAtMs = event.observed_at_ms;
    let target = runs.find(
      (candidate) =>
        sampledAtMs >= candidate[0].sampledAtMs && sampledAtMs <= candidate[candidate.length - 1].sampledAtMs
    );
    if (!target && runs.length) {
      target =
        sampledAtMs >= runs[runs.length - 1][runs[runs.length - 1].length - 1].sampledAtMs
          ? runs[runs.length - 1]
          : runs[0];
    }
    if (!target) {
      target = [];
      runs.push(target);
    }
    target.push({ sampledAtMs, point, synthetic: true });
  }

  for (const candidate of runs) {
    candidate.sort(
      (left, right) => left.sampledAtMs - right.sampledAtMs || Number(left.synthetic) - Number(right.synthetic)
    );
  }
  runs.sort((left, right) => left[0].sampledAtMs - right[0].sampledAtMs);
  return runs.flatMap((candidate, index) => [...(index === 0 ? [] : [null]), ...candidate.map(({ point }) => point)]);
};

const capacityChartDowntimeBridges = (
  history,
  series,
  activeInterval,
  chartWindow,
  currentPoint,
  nowMs,
  downtimeEvents
) => {
  if (series.source !== "aggregate") return [];
  const displayInterval = chartWindow ?? activeInterval;
  const samples = [...history]
    .sort((left, right) => (left?.sampled_at_ms ?? 0) - (right?.sampled_at_ms ?? 0))
    .map((sample) => ({
      sampledAtMs: sample?.sampled_at_ms,
      downtime: capacityChartSampleIsDowntime(sample),
      point: capacityChartPoint(sample, series, activeInterval, chartWindow),
    }));
  if (currentPoint) samples.push({ sampledAtMs: nowMs, downtime: false, point: currentPoint });

  const validSamples = samples.filter(
    (sample) =>
      typeof sample.sampledAtMs === "number" &&
      sample.point &&
      (!displayInterval ||
        (sample.sampledAtMs >= displayInterval.startAtMs && sample.sampledAtMs <= displayInterval.resetAtMs))
  );
  const markerTimes = [
    ...samples
      .filter(
        (sample) =>
          sample.downtime &&
          typeof sample.sampledAtMs === "number" &&
          (!displayInterval ||
            (sample.sampledAtMs >= displayInterval.startAtMs && sample.sampledAtMs <= displayInterval.resetAtMs))
      )
      .map((sample) => sample.sampledAtMs),
    ...capacityChartDowntimeEventTimes(downtimeEvents, displayInterval),
  ].sort((left, right) => left - right);

  const bridges = [];
  const seen = new Set();
  const addBridge = (left, right) => {
    if (!left?.point || !right?.point) return;
    const key = `${left.sampledAtMs}:${right.sampledAtMs}`;
    if (seen.has(key)) return;
    seen.add(key);
    bridges.push([left.point, right.point]);
  };

  // A missing 15-minute bucket is an unobserved interval. Keep it out of the
  // white path and show the connecting segment in the outage colour, even if
  // the older sample predates explicit downtime event recording.
  for (let index = 1; index < validSamples.length; index += 1) {
    const left = validSamples[index - 1];
    const right = validSamples[index];
    if (capacityChartSampleGapBetween(left, right)) addBridge(left, right);
  }

  for (const markerAtMs of markerTimes) {
    const left = [...validSamples].reverse().find((sample) => sample.sampledAtMs < markerAtMs);
    const right = validSamples.find((sample) => sample.sampledAtMs > markerAtMs);
    addBridge(left, right);
  }
  return bridges;
};

const capacityChartBridgePath = (bridges, plot) =>
  bridges
    .map(([from, to]) => {
      const fromX = plot.left + (from.elapsedPercent / 100) * plot.width;
      const fromY = plot.top + ((100 - from.remainingPercent) / 100) * plot.height;
      const toX = plot.left + (to.elapsedPercent / 100) * plot.width;
      const toY = plot.top + ((100 - to.remainingPercent) / 100) * plot.height;
      return `M${fromX.toFixed(2)} ${fromY.toFixed(2)} L${toX.toFixed(2)} ${toY.toFixed(2)}`;
    })
    .join(" ");

const capacityChartDowntimeBandCoordinates = (bridge, plot) => {
  const [from, to] = bridge ?? [];
  if (!from || !to) return null;
  const fromX = plot.left + (from.elapsedPercent / 100) * plot.width;
  const toX = plot.left + (to.elapsedPercent / 100) * plot.width;
  const left = Math.max(plot.left, Math.min(fromX, toX));
  const right = Math.min(plot.left + plot.width, Math.max(fromX, toX));
  if (!Number.isFinite(left) || !Number.isFinite(right) || right <= left) return null;
  return { x: left, width: right - left };
};

const capacityChartPath = (points, plot, options = {}) => {
  const anchorStart = options.anchorStart !== false;
  const anchorEnd = options.anchorEnd !== false;
  const runs = [];
  let run = [];
  for (const point of points) {
    if (!point) {
      if (run.length) runs.push(run);
      run = [];
      continue;
    }
    run.push(point);
  }
  if (run.length) runs.push(run);
  if (!runs.length) return "";

  let path = "";
  runs.forEach((runPoints, runIndex) => {
    const anchored = [];
    if (runIndex === 0 && anchorStart) anchored.push({ elapsedPercent: 0, remainingPercent: 100 });
    anchored.push(...runPoints);
    if (runIndex === runs.length - 1 && anchorEnd) {
      const last = runPoints[runPoints.length - 1];
      anchored.push({ elapsedPercent: 100, remainingPercent: last.remainingPercent });
    }

    let cursorX = Number.NEGATIVE_INFINITY;
    let connected = false;
    for (const point of anchored) {
      const x = plot.left + (point.elapsedPercent / 100) * plot.width;
      const y = plot.top + ((100 - point.remainingPercent) / 100) * plot.height;
      if (x < cursorX) continue;
      if (!connected) path += `M${x.toFixed(2)} ${y.toFixed(2)}`;
      path += ` H${x.toFixed(2)} V${y.toFixed(2)}`;
      cursorX = x;
      connected = true;
    }
  });
  return path;
};

const capacityChartActiveUsageWindow = (sources, nowMs) => {
  const codexWindows = sources
    .filter((source) => source?.source === "codex" && source.state !== "unavailable")
    .flatMap((source) => [source.windows?.primary, source.windows?.secondary])
    .map((window) => capacityChartWindow(window))
    .filter((interval) => interval !== null);
  const primaryWindows = sources
    .filter((source) => source?.source === "codex" && source.state !== "unavailable")
    .map((source) => capacityChartWindow(source.windows?.primary))
    .filter((interval) => interval !== null);
  // Primary is the account usage period. Secondary windows remain separate
  // series, but must not extend the shared axis into a later reset date.
  const usageWindows = primaryWindows.length > 0 ? primaryWindows : codexWindows;
  if (usageWindows.length > 0) {
    const startAtMs = Math.min(...usageWindows.map((interval) => interval.startAtMs));
    const latestResetAtMs = Math.max(...usageWindows.map((interval) => interval.resetAtMs));
    const durationMs = latestResetAtMs - startAtMs;
    return { startAtMs, resetAtMs: startAtMs + durationMs, durationMs };
  }
  return {
    startAtMs: nowMs - CAPACITY_CHART_MIN_DAYS * CAPACITY_CHART_DAY_MS,
    resetAtMs: nowMs,
    durationMs: CAPACITY_CHART_MIN_DAYS * CAPACITY_CHART_DAY_MS,
  };
};

const capacityChartHistoryWindow = (nowMs) => ({
  startAtMs: nowMs - CAPACITY_CHART_MIN_DAYS * CAPACITY_CHART_DAY_MS,
  resetAtMs: nowMs,
  durationMs: CAPACITY_CHART_MIN_DAYS * CAPACITY_CHART_DAY_MS,
});

const capacityChartInferredRateLimitResetMarkers = (history, displayWindow, downtimeEvents = []) => {
  if (!displayWindow) return [];
  const downtimeTimes = capacityChartDowntimeEventTimes(downtimeEvents, displayWindow);
  const samples = (Array.isArray(history) ? history : [])
    .filter((sample) => typeof sample?.sampled_at_ms === "number" && Number.isFinite(sample.sampled_at_ms))
    .sort((left, right) => left.sampled_at_ms - right.sampled_at_ms);
  const markers = [];
  for (let index = 1; index < samples.length; index += 1) {
    const previous = samples[index - 1];
    const current = samples[index];
    if (
      current.sampled_at_ms <= previous.sampled_at_ms ||
      capacityChartSampleGapBetween(previous, current) ||
      capacityChartDowntimeEventBetween(downtimeTimes, previous.sampled_at_ms, current.sampled_at_ms)
    )
      continue;
    const previousCodexSources = (Array.isArray(previous.sources) ? previous.sources : []).filter(
      (source) => source?.source === "codex"
    );
    for (const previousSource of previousCodexSources) {
      const slot = previousSource.slot;
      const currentSource = current.sources?.find(
        (source) => source?.source === "codex" && source.slot === slot
      );
      if (
        !previousSource ||
        !currentSource ||
        previousSource.state === "unavailable" ||
        currentSource.state === "unavailable" ||
        !/^[a-f0-9]{64}$/.test(previousSource.account_cohort_id ?? "") ||
        previousSource.account_cohort_id !== currentSource.account_cohort_id
      )
        continue;
      for (const window of ["primary", "secondary"]) {
        const previousWindow = previousSource.windows?.[window];
        const currentWindow = currentSource.windows?.[window];
        const previousUsedPercent = previousWindow?.used_percent;
        const currentUsedPercent = currentWindow?.used_percent;
        const previousResetAtMs = previousWindow?.reset_at_ms;
        const resetAtMs = currentWindow?.reset_at_ms;
        if (
          typeof previousUsedPercent !== "number" ||
          !Number.isFinite(previousUsedPercent) ||
          typeof currentUsedPercent !== "number" ||
          !Number.isFinite(currentUsedPercent) ||
          typeof previousResetAtMs !== "number" ||
          !Number.isFinite(previousResetAtMs) ||
          typeof resetAtMs !== "number" ||
          !Number.isFinite(resetAtMs) ||
          resetAtMs <= previousResetAtMs
        )
          continue;
        const capacityGain = previousUsedPercent - currentUsedPercent;
        if (
          capacityGain < CAPACITY_CHART_RESET_MIN_GAIN_PERCENTAGE_POINTS ||
          current.sampled_at_ms < displayWindow.startAtMs ||
          current.sampled_at_ms > displayWindow.resetAtMs
        )
          continue;
        markers.push({
          v: 1,
          event_id: `history-openai-${slot}-${window}-${previous.sampled_at_ms}-${current.sampled_at_ms}`,
          provider: "openai",
          slot,
          window,
          observed_at_ms: current.sampled_at_ms,
          previous_sampled_at_ms: previous.sampled_at_ms,
          previous_reset_at_ms: previousResetAtMs,
          reset_at_ms: resetAtMs,
          previous_used_percent: previousUsedPercent,
          current_used_percent: currentUsedPercent,
          capacity_gain_percentage_points: capacityGain,
          inferred_from_history: true,
        });
      }
    }
  }
  return markers;
};

const capacityChartRateLimitResetMarkers = (events, history, displayWindow, downtimeEvents = []) => {
  if (!displayWindow) return [];
  const inferredEvents = capacityChartInferredRateLimitResetMarkers(history, displayWindow, downtimeEvents);
  const recordedEvents = (Array.isArray(events) ? events : []).filter((event) => {
    const observedAtMs = event?.observed_at_ms;
    const previousSampledAtMs = event?.previous_sampled_at_ms;
    const previousResetAtMs = event?.previous_reset_at_ms;
    const resetAtMs = event?.reset_at_ms;
    const previousUsedPercent = event?.previous_used_percent;
    const currentUsedPercent = event?.current_used_percent;
    const capacityGain = event?.capacity_gain_percentage_points;
    return (
      event?.provider === "openai" &&
      Number.isInteger(event.slot) &&
      event.slot > 0 &&
      (event.window === "primary" || event.window === "secondary") &&
      typeof observedAtMs === "number" &&
      Number.isFinite(observedAtMs) &&
      typeof previousSampledAtMs === "number" &&
      Number.isFinite(previousSampledAtMs) &&
      previousSampledAtMs < observedAtMs &&
      typeof previousResetAtMs === "number" &&
      Number.isFinite(previousResetAtMs) &&
      typeof resetAtMs === "number" &&
      Number.isFinite(resetAtMs) &&
      resetAtMs > previousResetAtMs &&
      typeof previousUsedPercent === "number" &&
      Number.isFinite(previousUsedPercent) &&
      previousUsedPercent >= 0 &&
      previousUsedPercent <= 100 &&
      typeof currentUsedPercent === "number" &&
      Number.isFinite(currentUsedPercent) &&
      currentUsedPercent >= 0 &&
      currentUsedPercent <= 100 &&
      typeof capacityGain === "number" &&
      Number.isFinite(capacityGain) &&
      Math.abs(previousUsedPercent - currentUsedPercent - capacityGain) <= 0.001 &&
      capacityGain >= CAPACITY_CHART_RESET_MIN_GAIN_PERCENTAGE_POINTS &&
      observedAtMs >= displayWindow.startAtMs &&
      observedAtMs <= displayWindow.resetAtMs
    );
  });
  const markers = new Map();
  const candidates = [
    ...inferredEvents.filter(
      (inferred) =>
        !recordedEvents.some(
          (recorded) =>
            recorded?.slot === inferred.slot &&
            recorded?.window === inferred.window &&
            typeof recorded?.observed_at_ms === "number" &&
            recorded.observed_at_ms > inferred.previous_sampled_at_ms &&
            recorded.observed_at_ms <= inferred.observed_at_ms
        )
    ),
    ...recordedEvents,
  ];
  for (const event of candidates) {
    const observedAtMs = event?.observed_at_ms;
    if (
      event?.provider !== "openai" ||
      !Number.isInteger(event.slot) ||
      event.slot <= 0 ||
      (event.window !== "primary" && event.window !== "secondary") ||
      typeof observedAtMs !== "number" ||
      !Number.isFinite(observedAtMs) ||
      typeof event.capacity_gain_percentage_points !== "number" ||
      !Number.isFinite(event.capacity_gain_percentage_points) ||
      event.capacity_gain_percentage_points < CAPACITY_CHART_RESET_MIN_GAIN_PERCENTAGE_POINTS ||
      observedAtMs < displayWindow.startAtMs ||
      observedAtMs > displayWindow.resetAtMs
    )
      continue;
    const key = `${event.slot}:${event.window}:${observedAtMs}`;
    markers.set(key, event);
  }
  return [...markers.values()].sort(
    (left, right) =>
      left.observed_at_ms - right.observed_at_ms ||
      String(left.event_id ?? "").localeCompare(String(right.event_id ?? ""))
  );
};

const capacityChartMarkerX = (observedAtMs, chartWindow, plot) =>
  plot.left + ((observedAtMs - chartWindow.startAtMs) / chartWindow.durationMs) * plot.width;

const capacityChartPromptCacheBuckets = (snapshot, chartWindow) => {
  const bucketMs = snapshot?.prompt_cache?.bucket_ms;
  if (
    snapshot?.prompt_cache?.status !== "ready" ||
    bucketMs !== CAPACITY_CHART_BUCKET_MS ||
    !Array.isArray(snapshot?.prompt_cache?.buckets)
  )
    return [];
  const buckets = [];
  for (const bucket of snapshot.prompt_cache.buckets) {
    const bucketStartAtMs = bucket?.bucket_start_at_ms;
    const inputTokens = bucket?.input_tokens;
    const cachedInputTokens = bucket?.cached_input_tokens;
    const cacheWriteFieldsMissing =
      bucket?.cache_write_input_tokens === undefined && bucket?.cache_write_reported_sample_count === undefined;
    const cacheWriteInputTokens = cacheWriteFieldsMissing ? null : bucket?.cache_write_input_tokens;
    const cacheWriteReportedSampleCount = cacheWriteFieldsMissing ? 0 : bucket?.cache_write_reported_sample_count;
    const sampleCount = bucket?.sample_count;
    if (
      typeof bucketStartAtMs !== "number" ||
      !Number.isFinite(bucketStartAtMs) ||
      bucketStartAtMs < chartWindow.startAtMs ||
      bucketStartAtMs > chartWindow.resetAtMs ||
      typeof inputTokens !== "number" ||
      !Number.isSafeInteger(inputTokens) ||
      inputTokens <= 0 ||
      typeof cachedInputTokens !== "number" ||
      !Number.isSafeInteger(cachedInputTokens) ||
      cachedInputTokens < 0 ||
      cachedInputTokens > inputTokens ||
      (cacheWriteInputTokens !== null &&
        (typeof cacheWriteInputTokens !== "number" ||
          !Number.isSafeInteger(cacheWriteInputTokens) ||
          cacheWriteInputTokens < 0)) ||
      typeof cacheWriteReportedSampleCount !== "number" ||
      !Number.isSafeInteger(cacheWriteReportedSampleCount) ||
      cacheWriteReportedSampleCount < 0 ||
      cacheWriteReportedSampleCount > sampleCount ||
      (cacheWriteInputTokens === null) !== (cacheWriteReportedSampleCount === 0) ||
      typeof sampleCount !== "number" ||
      !Number.isSafeInteger(sampleCount) ||
      sampleCount <= 0
    )
      continue;
    buckets.push({
      bucketStartAtMs,
      bucketEndAtMs: bucketStartAtMs + bucketMs,
      inputTokens,
      cachedInputTokens,
      cacheWriteInputTokens,
      cacheWriteReportedSampleCount,
      sampleCount,
      cachedPercent: clampCapacityChartPercent((cachedInputTokens / inputTokens) * 100),
    });
  }
  return buckets.sort((left, right) => left.bucketStartAtMs - right.bucketStartAtMs);
};

const capacityChartScrollBehavior = () =>
  globalThis.matchMedia?.("(prefers-reduced-motion: reduce)")?.matches ? "auto" : "smooth";

const capacityChartScrollAmount = (scroll) => Math.max(80, Math.round(scroll.clientWidth * 0.8));

const capacityChartScrollMaximum = (scroll) =>
  Math.max(0, scroll.scrollWidth - Math.max(scroll.clientWidth, scroll.offsetWidth || 0));

const updateCapacityChartScrollControls = (scroll, olderButton, newerButton) => {
  const maximum = capacityChartScrollMaximum(scroll);
  olderButton.disabled = maximum <= 1 || scroll.scrollLeft <= 1;
  newerButton.disabled = maximum <= 1 || maximum - scroll.scrollLeft <= 1;
};

const rememberCapacityChartScroll = () => {
  const current = providerCapacityChart.querySelector("[data-capacity-chart-scroll]");
  const svg = current?.querySelector("[data-capacity-chart-svg]");
  if (!current || !svg) return;
  // A hidden view measures as zero width; recording that would drop the newest-edge intent.
  if (current.clientWidth <= 0) {
    capacityChartScrollNeedsVisiblePosition = true;
    return;
  }
  // A replacement made while hidden starts at scrollLeft 0; wait for its visible restore.
  if (capacityChartScrollNeedsVisiblePosition) return;
  const maximum = capacityChartScrollMaximum(current);
  const scrollLeft = Number.isFinite(current.scrollLeft) ? current.scrollLeft : 0;
  const clientWidth = current.clientWidth;
  const startAtMs = Number(svg.dataset.capacityChartStartAtMs);
  const durationMs = Number(svg.dataset.capacityChartDurationMs);
  const plotLeft = Number(svg.dataset.capacityChartPlotLeft);
  const plotWidth = Number(svg.dataset.capacityChartPlotWidth);
  const atNewestEdge = maximum <= 1 || maximum - scrollLeft <= 2;
  capacityChartFollowsLatest = atNewestEdge;
  capacityChartScrollState = {
    atNewestEdge,
    anchorAtMs:
      !atNewestEdge &&
      clientWidth > 0 &&
      Number.isFinite(startAtMs) &&
      Number.isFinite(durationMs) &&
      durationMs > 0 &&
      Number.isFinite(plotLeft) &&
      Number.isFinite(plotWidth) &&
      plotWidth > 0
        ? startAtMs + ((scrollLeft + clientWidth / 2 - plotLeft) / plotWidth) * durationMs
        : null,
  };
};

const restoreCapacityChartScroll = (scroll, displayWindow, plot) => {
  // The hidden view cannot be measured or scrolled; leaving the intent untouched
  // lets the next visible render place the chart on the newest edge.
  capacityChartScrollNeedsVisiblePosition = scroll.clientWidth <= 0;
  if (scroll.clientWidth <= 0) return;
  capacityChartScrollNeedsVisiblePosition = false;
  const maximum = capacityChartScrollMaximum(scroll);
  const state = capacityChartScrollState;
  let nextScrollLeft = maximum;
  if (!capacityChartFollowsLatest && typeof state?.anchorAtMs === "number" && Number.isFinite(state.anchorAtMs)) {
    const markerX = capacityChartMarkerX(state.anchorAtMs, displayWindow, plot);
    nextScrollLeft = markerX - scroll.clientWidth / 2;
  }
  scroll.scrollLeft = Math.max(0, Math.min(maximum, nextScrollLeft));
  rememberCapacityChartScroll();
};

const capacityChartOptimalSpendCoordinates = (activeWindow, resetMarkers, displayWindow, plot, nowMs) => {
  if (!displayWindow) return [];
  const segments = [];
  const seenStarts = new Set();
  const resetStarts = [
    ...new Set(
      (Array.isArray(resetMarkers) ? resetMarkers : [])
        .map((event) => event?.observed_at_ms)
        .filter((timestamp) => typeof timestamp === "number" && Number.isFinite(timestamp))
    ),
  ].sort((left, right) => left - right);
  const addWeeklySegment = (startAtMs, nextResetAtMs = Number.POSITIVE_INFINITY) => {
    if (!Number.isFinite(startAtMs) || seenStarts.has(startAtMs)) return;
    const endAtMs = Math.min(startAtMs + CAPACITY_CHART_OPTIMAL_WEEK_MS, nextResetAtMs);
    const visibleStartAtMs = Math.max(startAtMs, displayWindow.startAtMs);
    const visibleEndAtMs = Math.min(endAtMs, displayWindow.resetAtMs, nowMs);
    if (!Number.isFinite(visibleStartAtMs) || !Number.isFinite(visibleEndAtMs) || visibleEndAtMs <= visibleStartAtMs) {
      return;
    }
    const point = (timestamp) => ({
      x: capacityChartMarkerX(timestamp, displayWindow, plot),
      y:
        plot.top +
        (clampCapacityChartPercent(((timestamp - startAtMs) / CAPACITY_CHART_OPTIMAL_WEEK_MS) * 100) / 100) *
          plot.height,
    });
    seenStarts.add(startAtMs);
    segments.push({ start: point(visibleStartAtMs), end: point(visibleEndAtMs) });
  };

  for (const [index, startAtMs] of resetStarts.entries()) {
    addWeeklySegment(startAtMs, resetStarts[index + 1]);
  }
  if (!resetStarts.length) addWeeklySegment(activeWindow?.startAtMs);
  return segments;
};

const renderProviderCapacityChart = (snapshot, sources, fiveXxBuckets = []) => {
  rememberCapacityChartScroll();
  const history = Array.isArray(snapshot?.history) ? snapshot.history : [];
  const nowMs = Date.now();
  const chartWindow = capacityChartHistoryWindow(nowMs);
  const activeUsageWindow = capacityChartActiveUsageWindow(sources, nowMs);
  const width = capacityChartIntrinsicWidth(chartWindow);
  const plot = {
    left: CAPACITY_CHART_PLOT_LEFT,
    top: CAPACITY_CHART_PLOT_TOP,
    width: Math.max(1, width - CAPACITY_CHART_PLOT_LEFT - CAPACITY_CHART_PLOT_RIGHT),
    height: capacityChartPlotHeight(),
  };
  const height = plot.top + plot.height + CAPACITY_CHART_PLOT_BOTTOM;
  const chartTicks = capacityChartTickConfig(chartWindow, plot.width);
  const chartSectionMs = chartWindow.durationMs / chartTicks.count;
  const promptCacheBuckets = capacityChartPromptCacheBuckets(snapshot, chartWindow);
  const figure = document.createElement("figure");
  figure.dataset.capacityChartFigure = "";
  figure.style.setProperty("--capacity-chart-height-px", `${height}px`);
  const chartHeader = document.createElement("div");
  chartHeader.dataset.capacityChartHeader = "";
  const title = document.createElement("h3");
  title.textContent = "Capacity";
  const range = document.createElement("span");
  range.dataset.capacityChartRange = "";
  range.textContent = "7 days";
  chartHeader.append(title, range);
  figure.appendChild(chartHeader);

  const legend = document.createElement("div");
  legend.dataset.capacityChartLegend = "";
  legend.setAttribute("role", "list");
  for (const series of [
    { key: "cached-input", label: "Cached input share" },
    ...CAPACITY_CHART_SERIES,
    ...claudeCapacityChartSeries(snapshot, claudeHistoryAccountId(snapshot)),
    { key: "rate-limit-reset", label: "Reset" },
    { key: "openai-downtime", label: "Downtime" },
    { key: "inference-error", label: "Errors (5xx)" },
    { key: "optimal-spend", label: "Spend target" },
  ]) {
    const item = document.createElement("span");
    item.dataset.capacityLegendItem = series.key;
    item.setAttribute("role", "listitem");
    const swatch = document.createElement("span");
    swatch.dataset.capacityLegendSwatch = "";
    swatch.setAttribute("aria-hidden", "true");
    if (series.key.startsWith("claude-meter-")) swatch.style.backgroundColor = "currentColor";
    const label = document.createElement("span");
    label.textContent = series.label;
    item.append(swatch, label);
    legend.appendChild(item);
  }
  figure.appendChild(legend);

  const svg = capacityChartSvgElement("svg", {
    viewBox: `0 0 ${width} ${height}`,
    width,
    height,
    preserveAspectRatio: "xMinYMin meet",
    role: "img",
    "aria-label":
      "Observed Codex and Claude capacity and cached input over seven days; missing observations and resets are not interpolated",
    focusable: "false",
  });
  svg.dataset.capacityChartSvg = "";
  svg.dataset.capacityChartStartAtMs = String(chartWindow.startAtMs);
  svg.dataset.capacityChartDurationMs = String(chartWindow.durationMs);
  svg.dataset.capacityChartPlotLeft = String(plot.left);
  svg.dataset.capacityChartPlotWidth = String(plot.width);
  svg.style.width = `${width}px`;

  const currentSample = { sampled_at_ms: nowMs, sources };
  const aggregateDowntimeBridges = capacityChartDowntimeBridges(
    history,
    CAPACITY_CHART_SERIES[0],
    chartWindow,
    chartWindow,
    capacityChartPoint(currentSample, CAPACITY_CHART_SERIES[0], chartWindow, chartWindow),
    nowMs,
    snapshot?.downtime_events
  );
  const defs = capacityChartSvgElement("defs");
  const downtimePattern = capacityChartSvgElement("pattern", {
    id: "capacity-chart-downtime-stripes",
    width: 12,
    height: 12,
    patternUnits: "userSpaceOnUse",
  });
  const downtimeStripe = capacityChartSvgElement("path", {
    d: "M-3 -3L15 15 M-3 9L3 15 M9 -3L15 3",
    fill: "none",
    "stroke-opacity": 0.3,
    "stroke-width": 1.25,
  });
  downtimeStripe.dataset.capacityDowntimeStripe = "";
  downtimePattern.appendChild(downtimeStripe);
  const resetPattern = capacityChartSvgElement("pattern", {
    id: "capacity-chart-rate-limit-reset-stripes",
    width: 10,
    height: 10,
    patternUnits: "userSpaceOnUse",
  });
  const resetStripe = capacityChartSvgElement("path", {
    d: "M-2 10L10 -2 M3 12L12 3",
    fill: "none",
    "stroke-opacity": 0.72,
    "stroke-width": 1.5,
  });
  resetStripe.dataset.capacityResetStripe = "";
  resetPattern.appendChild(resetStripe);
  defs.append(downtimePattern, resetPattern);
  svg.appendChild(defs);

  for (const bucket of promptCacheBuckets) {
    const visibleStartAtMs = Math.max(bucket.bucketStartAtMs, chartWindow.startAtMs);
    const visibleEndAtMs = Math.min(bucket.bucketEndAtMs, chartWindow.resetAtMs);
    if (visibleEndAtMs <= visibleStartAtMs) continue;
    const startX = capacityChartMarkerX(visibleStartAtMs, chartWindow, plot);
    const endX = capacityChartMarkerX(visibleEndAtMs, chartWindow, plot);
    const barWidth = Math.max(0.75, endX - startX - 0.45);
    const barHeight = (bucket.cachedPercent / 100) * plot.height;
    const group = capacityChartSvgElement("g");
    group.dataset.capacityCacheBucket = String(bucket.bucketStartAtMs);
    const traffic = capacityChartSvgElement("rect", {
      x: startX,
      y: plot.top,
      width: barWidth,
      height: plot.height,
    });
    traffic.dataset.capacityCacheTraffic = "";
    const cached = capacityChartSvgElement("rect", {
      x: startX,
      y: plot.top + plot.height - barHeight,
      width: barWidth,
      height: barHeight,
    });
    cached.dataset.capacityCacheFill = "";
    const tooltip = capacityChartSvgElement("title");
    const cacheWriteText =
      bucket.cacheWriteInputTokens === null
        ? "cache writes unavailable"
        : `${formatNumber(bucket.cacheWriteInputTokens)} written to cache across ${formatNumber(
            bucket.cacheWriteReportedSampleCount
          )} response${bucket.cacheWriteReportedSampleCount === 1 ? "" : "s"}`;
    tooltip.textContent = `${formatCapacityTimestamp(bucket.bucketStartAtMs)} · ${quotaPercentFormatter.format(
      bucket.cachedPercent
    )}% cached · ${formatNumber(bucket.cachedInputTokens)} of ${formatNumber(
      bucket.inputTokens
    )} input tokens · ${cacheWriteText} · ${formatNumber(bucket.sampleCount)} response${
      bucket.sampleCount === 1 ? "" : "s"
    }`;
    group.setAttribute("aria-label", tooltip.textContent);
    group.append(tooltip, traffic, cached);
    svg.appendChild(group);
  }

  for (const bridge of aggregateDowntimeBridges) {
    const band = capacityChartDowntimeBandCoordinates(bridge, plot);
    if (!band) continue;
    const background = capacityChartSvgElement("rect", {
      x: band.x,
      y: plot.top,
      width: band.width,
      height: plot.height,
      "fill-opacity": 0.055,
    });
    background.dataset.capacityDowntimeBand = "openai";
    background.style.fill = "var(--danger)";
    background.setAttribute("aria-hidden", "true");
    const stripes = capacityChartSvgElement("rect", {
      x: band.x,
      y: plot.top,
      width: band.width,
      height: plot.height,
      fill: "url(#capacity-chart-downtime-stripes)",
    });
    stripes.dataset.capacityDowntimeBand = "openai";
    stripes.setAttribute("aria-hidden", "true");
    svg.append(background, stripes);
  }

  const rateLimitResetMarkers = capacityChartRateLimitResetMarkers(
    snapshot?.rate_limit_reset_events,
    history,
    chartWindow,
    snapshot?.downtime_events
  );
  for (const event of rateLimitResetMarkers) {
    const markerX = capacityChartMarkerX(event.observed_at_ms, chartWindow, plot);
    const markerWidth = CAPACITY_CHART_RESET_BAND_WIDTH_PX;
    const markerLeft = Math.max(plot.left, Math.min(plot.left + plot.width - markerWidth, markerX - markerWidth / 2));
    const marker = capacityChartSvgElement("g");
    const background = capacityChartSvgElement("rect", {
      x: markerLeft,
      y: plot.top,
      width: markerWidth,
      height: plot.height,
      "fill-opacity": 0.16,
    });
    background.style.fill = "var(--success)";
    const stripes = capacityChartSvgElement("rect", {
      x: markerLeft,
      y: plot.top,
      width: markerWidth,
      height: plot.height,
      fill: "url(#capacity-chart-rate-limit-reset-stripes)",
    });
    const centerLine = capacityChartSvgElement("line", {
      x1: markerX,
      y1: plot.top,
      x2: markerX,
      y2: plot.top + plot.height,
      "stroke-opacity": 0.96,
      "stroke-width": 2,
    });
    marker.dataset.capacityRateLimitReset = event.event_id || `${event.slot}-${event.window}-${event.observed_at_ms}`;
    marker.setAttribute(
      "aria-label",
      `OpenAI ${event.window} rate-limit reset for account ${event.slot}: ${quotaPercentFormatter.format(
        event.capacity_gain_percentage_points
      )} percentage points of capacity gained`
    );
    marker.append(background, stripes, centerLine);
    svg.appendChild(marker);
  }

  const visibleFiveXxBuckets = (Array.isArray(fiveXxBuckets) ? fiveXxBuckets : []).filter(
    (bucket) =>
      Number.isFinite(bucket?.bucket_start_at_ms) &&
      Number.isSafeInteger(bucket?.count) &&
      bucket.count > 0 &&
      bucket.bucket_start_at_ms >= chartWindow.startAtMs &&
      bucket.bucket_start_at_ms <= chartWindow.resetAtMs
  );
  const fiveXxMarkerElements = new Map();
  for (const bucket of visibleFiveXxBuckets) {
    const markerX = capacityChartMarkerX(bucket.bucket_start_at_ms, chartWindow, plot);
    const marker = capacityChartSvgElement("g");
    marker.dataset.capacityInferenceError = String(bucket.bucket_start_at_ms);
    marker.setAttribute("role", "img");
    marker.setAttribute("tabindex", "0");
    marker.setAttribute(
      "aria-label",
      `${bucket.count} failed inference response${
        bucket.count === 1 ? "" : "s"
      } (HTTP 5xx) during the 15-minute bucket starting ${formatCapacityTimestamp(bucket.bucket_start_at_ms)}`
    );
    const line = capacityChartSvgElement("line", {
      x1: markerX,
      y1: plot.top - 4,
      x2: markerX,
      y2: plot.top + plot.height,
      "stroke-opacity": 0.72,
      "stroke-dasharray": "2 5",
      "stroke-width": 1.5,
    });
    const markerY = plot.top - 10;
    const diamond = capacityChartSvgElement("path", {
      d: `M ${markerX} ${markerY - 5} L ${markerX + 5} ${markerY} L ${markerX} ${markerY + 5} L ${
        markerX - 5
      } ${markerY} Z`,
      "stroke-width": 1,
    });
    const tooltip = capacityChartSvgElement("title");
    tooltip.textContent = marker.getAttribute("aria-label");
    marker.append(tooltip, line, diamond);
    svg.appendChild(marker);
    fiveXxMarkerElements.set(String(bucket.bucket_start_at_ms), marker);
  }

  for (const remaining of [100, 75, 50, 25, 0]) {
    const y = plot.top + ((100 - remaining) / 100) * plot.height;
    const grid = capacityChartSvgElement("line", {
      x1: plot.left,
      y1: y,
      x2: plot.left + plot.width,
      y2: y,
    });
    grid.dataset.capacityChartGrid = "";
    svg.appendChild(grid);
    const label = capacityChartSvgElement("text", { x: plot.left - 8, y: y + 4, "text-anchor": "end" });
    label.textContent = `${remaining}%`;
    label.dataset.capacityChartAxisLabel = "y";
    svg.appendChild(label);
  }
  for (let tickIndex = 0; tickIndex <= chartTicks.count; tickIndex += 1) {
    const x = plot.left + (tickIndex / chartTicks.count) * plot.width;
    const tick = capacityChartSvgElement("line", { x1: x, y1: plot.top, x2: x, y2: plot.top + plot.height });
    tick.dataset.capacityChartGrid = "";
    svg.appendChild(tick);
    const label = capacityChartSvgElement("text", {
      x,
      y: plot.top + plot.height + 22,
      "text-anchor": tickIndex === 0 ? "start" : tickIndex === chartTicks.count ? "end" : "middle",
    });
    label.textContent = chartTicks.formatter.format(new Date(chartWindow.startAtMs + tickIndex * chartSectionMs));
    label.dataset.capacityChartAxisLabel = "x";
    svg.appendChild(label);
  }

  const xAxisTitle = capacityChartSvgElement("text", {
    x: plot.left + plot.width / 2,
    y: height - 8,
    "text-anchor": "middle",
  });
  xAxisTitle.textContent = "Trailing 7-day provider analytics";
  xAxisTitle.dataset.capacityChartAxisTitle = "x";
  svg.appendChild(xAxisTitle);
  const yAxisTitle = capacityChartSvgElement("text", {
    x: 12,
    y: plot.top + plot.height / 2,
    transform: `rotate(-90 12 ${plot.top + plot.height / 2})`,
    "text-anchor": "middle",
  });
  yAxisTitle.textContent = "Percent";
  yAxisTitle.dataset.capacityChartAxisTitle = "y";
  svg.appendChild(yAxisTitle);

  const optimalSpendCoordinates = capacityChartOptimalSpendCoordinates(
    activeUsageWindow,
    rateLimitResetMarkers,
    chartWindow,
    plot,
    nowMs
  );
  for (const [index, coordinates] of optimalSpendCoordinates.entries()) {
    const optimalSpendTrend = capacityChartSvgElement("line", {
      x1: coordinates.start.x,
      y1: coordinates.start.y,
      x2: coordinates.end.x,
      y2: coordinates.end.y,
    });
    optimalSpendTrend.dataset.capacityTrend = "optimal-spend";
    optimalSpendTrend.setAttribute("role", "img");
    optimalSpendTrend.setAttribute("aria-label", `Optimal token spend for weekly reset ${index + 1}`);
    svg.appendChild(optimalSpendTrend);
  }

  const pacing = capacityChartSpendPacing(activeUsageWindow, sources, nowMs);
  const currentX = capacityChartMarkerX(nowMs, chartWindow, plot);
  const reticule = capacityChartSvgElement("line", {
    x1: currentX,
    y1: plot.top,
    x2: currentX,
    y2: plot.top + plot.height,
  });
  reticule.dataset.capacityReticule = "current-time";
  reticule.setAttribute("role", "img");
  reticule.setAttribute("aria-label", "Current time in usage period");
  svg.appendChild(reticule);

  for (const series of CAPACITY_CHART_SERIES) {
    const activeInterval =
      series.source === "aggregate" || series.source === "metered" ? chartWindow : activeUsageWindow;
    const shouldRender = true;
    const currentPoint = shouldRender ? capacityChartPoint(currentSample, series, activeInterval, chartWindow) : null;
    const chartPoints = shouldRender
      ? capacityChartSeriesPoints(
          history,
          series,
          activeInterval,
          chartWindow,
          currentPoint,
          nowMs,
          snapshot?.reset_events,
          snapshot?.downtime_events
        )
      : [];
    const path = capacityChartSvgElement("path", {
      d: capacityChartPath(chartPoints, plot, {
        anchorStart: false,
        anchorEnd: false,
      }),
      fill: "none",
    });
    path.style.fill = "none";
    path.dataset.capacitySeries = series.key;
    path.setAttribute("role", "img");
    path.setAttribute("aria-label", series.label);
    svg.appendChild(path);

    const downtimeBridges =
      series.source === "aggregate"
        ? aggregateDowntimeBridges
        : capacityChartDowntimeBridges(
            history,
            series,
            activeInterval,
            chartWindow,
            currentPoint,
            nowMs,
            snapshot?.downtime_events
          );
    if (downtimeBridges.length) {
      const downtimePath = capacityChartSvgElement("path", {
        d: capacityChartBridgePath(downtimeBridges, plot),
        fill: "none",
      });
      downtimePath.style.fill = "none";
      downtimePath.dataset.capacityDowntime = "openai";
      downtimePath.setAttribute("role", "img");
      downtimePath.setAttribute("aria-label", "OpenAI downtime between observed capacity samples");
      svg.appendChild(downtimePath);
    }
  }

  const chartBody = document.createElement("div");
  chartBody.dataset.capacityChartBody = "";
  const chartScroll = document.createElement("div");
  chartScroll.dataset.capacityChartScroll = "";
  chartScroll.tabIndex = 0;
  chartScroll.setAttribute("role", "region");
  chartScroll.setAttribute("aria-label", "Scrollable seven-day provider analytics history");
  renderClaudeHistoryPaths(svg, snapshot, chartWindow, plot);
  chartScroll.appendChild(svg);

  const chartScrollControls = document.createElement("div");
  chartScrollControls.dataset.capacityChartScrollControls = "";
  chartScrollControls.setAttribute("role", "group");
  chartScrollControls.setAttribute("aria-label", "History navigation");
  const olderButton = document.createElement("button");
  olderButton.type = "button";
  olderButton.textContent = "← Older";
  olderButton.setAttribute("aria-label", "Scroll to older provider analytics");
  const newerButton = document.createElement("button");
  newerButton.type = "button";
  newerButton.textContent = "Newer →";
  newerButton.setAttribute("aria-label", "Scroll to newer provider analytics");
  chartScrollControls.append(olderButton, newerButton);

  const syncCapacityChartScroll = () => {
    rememberCapacityChartScroll();
    updateCapacityChartScrollControls(chartScroll, olderButton, newerButton);
  };
  chartScroll.addEventListener("scroll", syncCapacityChartScroll, { passive: true });
  olderButton.addEventListener("click", () => {
    chartScroll.scrollBy({ left: -capacityChartScrollAmount(chartScroll), behavior: capacityChartScrollBehavior() });
  });
  newerButton.addEventListener("click", () => {
    chartScroll.scrollBy({ left: capacityChartScrollAmount(chartScroll), behavior: capacityChartScrollBehavior() });
  });
  chartScroll.addEventListener("keydown", (event) => {
    const amount = capacityChartScrollAmount(chartScroll);
    if (event.key === "ArrowLeft" || event.key === "PageUp") {
      event.preventDefault();
      chartScroll.scrollBy({ left: -amount, behavior: capacityChartScrollBehavior() });
    } else if (event.key === "ArrowRight" || event.key === "PageDown") {
      event.preventDefault();
      chartScroll.scrollBy({ left: amount, behavior: capacityChartScrollBehavior() });
    } else if (event.key === "Home") {
      event.preventDefault();
      chartScroll.scrollTo({ left: 0, behavior: capacityChartScrollBehavior() });
    } else if (event.key === "End") {
      event.preventDefault();
      chartScroll.scrollTo({ left: chartScroll.scrollWidth, behavior: capacityChartScrollBehavior() });
    }
  });
  const chartPane = document.createElement("div");
  chartPane.dataset.capacityChartPane = "";
  chartPane.append(chartScroll, chartScrollControls);
  chartBody.append(chartPane);
  const details = document.createElement("details");
  details.dataset.providerDetails = "";
  const detailsSummary = document.createElement("summary");
  detailsSummary.textContent = "History details";
  details.open = providerCapacityChart.querySelector("details")?.open === true;
  details.append(detailsSummary, renderCapacitySpendSummary(pacing, activeUsageWindow));
  figure.appendChild(chartBody);
  if (visibleFiveXxBuckets.length) {
    const errorSummary = document.createElement("div");
    errorSummary.dataset.capacityErrorSummary = "";
    const errorSummaryHeader = document.createElement("div");
    errorSummaryHeader.dataset.capacityEventHeader = "";
    const errorSummaryTitle = document.createElement("strong");
    errorSummaryTitle.textContent = "Failed inference buckets";
    const errorCount = visibleFiveXxBuckets.reduce((total, bucket) => total + bucket.count, 0);
    const errorSummaryMeta = document.createElement("span");
    errorSummaryMeta.textContent = `${errorCount} failed response${
      errorCount === 1 ? "" : "s"
    } in ${visibleFiveXxBuckets.length} bucket${visibleFiveXxBuckets.length === 1 ? "" : "s"}`;
    errorSummaryHeader.append(errorSummaryTitle, errorSummaryMeta);
    const errorNavigation = document.createElement("div");
    errorNavigation.dataset.capacityErrorNavigation = "";
    errorNavigation.setAttribute("role", "group");
    errorNavigation.setAttribute("aria-label", "Recent failed inference response buckets");
    const recentBuckets = [...visibleFiveXxBuckets]
      .sort((left, right) => right.bucket_start_at_ms - left.bucket_start_at_ms)
      .slice(0, 12);
    for (const bucket of recentBuckets) {
      const button = document.createElement("button");
      button.type = "button";
      button.dataset.capacityErrorBucket = String(bucket.bucket_start_at_ms);
      button.textContent = `${formatCapacityTimestamp(bucket.bucket_start_at_ms)} · ${bucket.count} failed`;
      button.setAttribute(
        "aria-label",
        `${bucket.count} failed inference response${bucket.count === 1 ? "" : "s"}, 15-minute bucket starting ${formatCapacityTimestamp(
          bucket.bucket_start_at_ms
        )}. Move the chart to this marker.`
      );
      button.addEventListener("click", () => {
        const markerX = capacityChartMarkerX(bucket.bucket_start_at_ms, chartWindow, plot);
        chartScroll.scrollTo({
          left: Math.max(0, markerX - chartScroll.clientWidth / 2),
          behavior: capacityChartScrollBehavior(),
        });
        fiveXxMarkerElements.get(String(bucket.bucket_start_at_ms))?.focus({ preventScroll: true });
      });
      errorNavigation.appendChild(button);
    }
    errorSummary.append(errorSummaryHeader, errorNavigation);
    details.appendChild(errorSummary);
  }
  if (rateLimitResetMarkers.length) {
    const navigation = document.createElement("nav");
    navigation.dataset.capacityResetNavigation = "";
    navigation.setAttribute("aria-label", "Rate-limit reset markers");
    for (const [index, event] of rateLimitResetMarkers.entries()) {
      const button = document.createElement("button");
      button.type = "button";
      button.dataset.capacityReset = event.event_id || `${event.slot}-${event.window}-${event.observed_at_ms}`;
      button.textContent = `${formatCapacityTimestamp(event.observed_at_ms)} · +${quotaPercentFormatter.format(
        event.capacity_gain_percentage_points
      )} pp`;
      button.setAttribute(
        "aria-label",
        `Go to rate-limit reset ${
          index + 1
        } of ${rateLimitResetMarkers.length}, account ${event.slot} ${event.window} window, ${quotaPercentFormatter.format(
          event.capacity_gain_percentage_points
        )} percentage points of capacity gained and timer reset`
      );
      button.addEventListener("click", () => {
        const markerX = capacityChartMarkerX(event.observed_at_ms, chartWindow, plot);
        chartScroll.scrollTo({
          left: Math.max(0, markerX - chartScroll.clientWidth / 2),
          behavior: capacityChartScrollBehavior(),
        });
      });
      navigation.appendChild(button);
    }
    details.appendChild(navigation);
  }
  const caption = document.createElement("p");
  caption.dataset.capacityChartMeta = "";
  const samples = history.filter((sample) => typeof sample?.sampled_at_ms === "number");
  const staleNotes = [
    sources.some((source) => source?.source === "codex" && source?.state === "stale") ? "Codex samples stale" : null,
  ].filter((note) => note !== null);
  const staleSuffix = staleNotes.length ? ` · ${staleNotes.join(" · ")}` : "";
  const resetEvents = Array.isArray(snapshot?.reset_events) ? snapshot.reset_events : [];
  const resetSuffix = resetEvents.length
    ? ` · ${resetEvents.length} verified reset${resetEvents.length === 1 ? "" : "s"}`
    : "";
  const rateLimitResetSuffix = rateLimitResetMarkers.length
    ? ` · ${rateLimitResetMarkers.length} observed rate-limit reset${rateLimitResetMarkers.length === 1 ? "" : "s"}`
    : "";
  const downtimeBridgeCount = capacityChartDowntimeBridges(
    history,
    CAPACITY_CHART_SERIES[0],
    chartWindow,
    chartWindow,
    capacityChartPoint(currentSample, CAPACITY_CHART_SERIES[0], chartWindow, chartWindow),
    nowMs,
    snapshot?.downtime_events
  ).length;
  const downtimeSuffix = downtimeBridgeCount
    ? ` · ${downtimeBridgeCount} OpenAI downtime bridge${downtimeBridgeCount === 1 ? "" : "s"}`
    : "";
  const fiveXxCount = visibleFiveXxBuckets.reduce((total, bucket) => total + bucket.count, 0);
  const fiveXxSuffix = fiveXxCount
    ? ` · ${fiveXxCount} failed inference response${fiveXxCount === 1 ? "" : "s"} (HTTP 5xx)`
    : "";
  const latestCacheBucket = promptCacheBuckets.at(-1);
  const latestCacheWrite =
    latestCacheBucket?.cacheWriteInputTokens === null
      ? "cache writes unavailable"
      : latestCacheBucket
        ? `${formatNumber(latestCacheBucket.cacheWriteInputTokens)} written to cache`
        : null;
  const cacheSuffix =
    snapshot?.prompt_cache?.status !== "ready"
      ? " · cache analytics unavailable"
      : latestCacheBucket
        ? ` · ${promptCacheBuckets.length} cache bucket${promptCacheBuckets.length === 1 ? "" : "s"} · latest ${quotaPercentFormatter.format(
            latestCacheBucket.cachedPercent
          )}% cached · ${latestCacheWrite} at ${formatCapacityTimestamp(latestCacheBucket.bucketStartAtMs)}`
        : " · no cache-token history yet";
  caption.textContent = samples.length
    ? `15-minute buckets · ${formatCapacityTimestamp(samples[0].sampled_at_ms)} → ${formatCapacityTimestamp(
        samples[samples.length - 1].sampled_at_ms
      )} · ${samples.length} sample${
        samples.length === 1 ? "" : "s"
      }${resetSuffix}${rateLimitResetSuffix}${downtimeSuffix}${fiveXxSuffix}${cacheSuffix}${staleSuffix}`
    : `No retained capacity samples yet · trailing seven-day window${resetSuffix}${rateLimitResetSuffix}${downtimeSuffix}${fiveXxSuffix}${cacheSuffix}${staleSuffix}`;
  details.appendChild(caption);
  const claudeCaption = document.createElement("p");
  claudeCaption.dataset.capacityClaudeHistory = "";
  claudeCaption.textContent = claudeHistorySummary(snapshot, nowMs);
  details.appendChild(claudeCaption);
  figure.appendChild(details);
  providerCapacityChart.replaceChildren(figure);
  restoreCapacityChartScroll(chartScroll, chartWindow, plot);
  updateCapacityChartScrollControls(chartScroll, olderButton, newerButton);
};

/**
 * Paid-fallback ledger growth, measured by the daily counters and carried on the
 * capacity payload. The byte figures are logical JSON-row estimates, not the
 * physical SQLite/WAL footprint of the shared KV database and not total host
 * storage. Reaching the threshold reuses the existing warning treatment.
 */
const renderProviderCapacityLedger = (snapshot) => {
  const ledgerGrowth = snapshot?.ledger_growth;
  if (!ledgerGrowth || typeof ledgerGrowth !== "object") {
    providerCapacityLedger.textContent = "";
    delete providerCapacityLedger.dataset.tone;
    return;
  }
  if (ledgerGrowth.scan !== "ok") {
    providerCapacityLedger.textContent = "Ledger growth counters could not be read from KV.";
    delete providerCapacityLedger.dataset.tone;
    return;
  }
  const parts = [];
  if (typeof ledgerGrowth.estimated_retained_raw_bytes === "number") {
    parts.push(
      `~${formatByteSize(ledgerGrowth.estimated_retained_raw_bytes)} of retained settled rows over ${formatNumber(
        ledgerGrowth.retention_days ?? 365
      )} days`
    );
  }
  if (typeof ledgerGrowth.avg_row_bytes === "number") {
    parts.push(`~${formatNumber(Math.round(ledgerGrowth.avg_row_bytes))} B per settled row`);
  }
  const projection = Array.isArray(ledgerGrowth.projections)
    ? (ledgerGrowth.projections.find((entry) => entry?.window_days === 30) ?? ledgerGrowth.projections.at(-1))
    : null;
  if (projection && typeof projection.avg_read_units_per_view === "number") {
    parts.push(
      `${formatNumber(projection.avg_read_units_per_view)} KV read units per ${
        projection.window_days ?? 30
      }-day quota projection`
    );
  }
  if (!parts.length) parts.push("no settled rows measured yet");
  const threshold = formatByteSize(
    typeof ledgerGrowth.alert_threshold_bytes === "number" ? ledgerGrowth.alert_threshold_bytes : 0
  );
  const alert = ledgerGrowth.alert === true;
  parts.push(alert ? `storage alert ≥ ${threshold}` : `alert at ${threshold}`);
  providerCapacityLedger.textContent = `Ledger estimate: ${parts.join(" · ")}. JSON-row estimate, not total storage.`;
  if (alert) providerCapacityLedger.dataset.tone = "warning";
  else delete providerCapacityLedger.dataset.tone;
};

const renderPromptCacheWarnings = (snapshot) => {
  const warnings = Array.isArray(snapshot?.warnings) ? snapshot.warnings : [];
  promptCacheWarningList.replaceChildren();
  promptCacheWarnings.hidden = warnings.length === 0;
  for (const warning of warnings) {
    const item = document.createElement("li");
    const title = document.createElement("strong");
    title.textContent = `${warning.model} · ${warning.provider}`;
    const details = document.createElement("span");
    details.textContent = `${(warning.miss_requests ?? warning.zero_cache_requests).toLocaleString()} misses · ${warning.input_tokens?.toLocaleString() ?? "—"} input tokens · ${warning.cached_input_tokens.toLocaleString()} cached · ${warning.cache_write_input_tokens?.toLocaleString() ?? "—"} written`;
    const session = document.createElement("span");
    session.textContent = `Session ${warning.session_ref} · Last miss ${formatDate(warning.last_miss_at_ms)}`;
    item.append(title, details, session);
    promptCacheWarningList.append(item);
  }
  const additional = Number.isSafeInteger(snapshot?.active_count) ? snapshot.active_count - warnings.length : 0;
  promptCacheWarningOverflow.hidden = additional <= 0;
  promptCacheWarningOverflow.textContent = additional > 0 ? `${additional.toLocaleString()} more active warnings` : "";
};

const renderProviderCapacity = (snapshot, fiveXxBuckets = []) => {
  const rawSources = Array.isArray(snapshot?.sources) ? snapshot.sources : [];
  const sources = codexCapacitySourcesForDisplay(rawSources);
  const claude = snapshot?.claude && typeof snapshot.claude === "object" ? snapshot.claude : null;
  const claudeAccounts = Array.isArray(snapshot?.claude_accounts) ? snapshot.claude_accounts : null;
  latestProviderCapacityChartState = { snapshot, sources, claude, claudeAccounts, fiveXxBuckets };
  renderProviderCapacityChart(snapshot, sources, fiveXxBuckets);
  renderProviderCapacityList(sources, claude, claudeAccounts);

  const displayedSources = [...sources, ...claudeCapacitySourcesForDisplay(claude, claudeAccounts)];
  const unavailableSources = displayedSources.filter(
    (source) => source.state === "unavailable" && source.failure_kind !== "not_configured"
  );
  const unavailableCount = unavailableSources.length;
  const staleCount = displayedSources.filter((source) => source.state === "stale").length;
  const cacheAnalyticsUnavailable = snapshot?.prompt_cache?.status !== "ready";
  if (displayedSources.length === 0) {
    setBadge(providerCapacityBadge, "unknown", "No subscriptions configured");
  } else if (unavailableCount === displayedSources.length) {
    setBadge(providerCapacityBadge, "unknown", "Quota unavailable");
  } else if (unavailableCount > 0) {
    setBadge(providerCapacityBadge, "unknown", `Partial quota · ${unavailableCount} unavailable`);
  } else if (staleCount > 0) {
    setBadge(providerCapacityBadge, "unknown", `Quota stale · ${staleCount} source${staleCount === 1 ? "" : "s"}`);
  } else if (cacheAnalyticsUnavailable) {
    setBadge(providerCapacityBadge, "unknown", "Cache analytics unavailable");
  } else {
    setBadge(providerCapacityBadge, "ok", "Up to date");
  }
  const snapshotAt = typeof snapshot?.snapshot_at_ms === "number" ? snapshot.snapshot_at_ms : null;
  const cacheState = typeof snapshot?.cache_state === "string" ? snapshot.cache_state : "unavailable";
  providerCapacityUpdated.textContent = `Snapshot ${formatCapacityTimestamp(snapshotAt)} · ${cacheState}`;
  renderProviderCapacityLedger(snapshot);
};

const loadProviderCapacity = async () => {
  if (providerCapacityLoading) return false;
  const token = getAdminToken();
  if (!adminAccessState.isAdmin || !hasAdminCredential()) {
    setBadge(providerCapacityBadge, "bad", "Sign in required");
    return false;
  }
  // The capacity list renders on Analytics too: make sure the per-subscription
  // settings (banked resets, overage) are loaded for that view as well.
  if (!codexProviderSettingsLoadedAt || codexResetSettingsToken !== token) void loadProviders();
  const requestEpoch = adminCacheEpoch;
  providerCapacityLoading = true;
  setBadge(providerCapacityBadge, "unknown", providerCapacityLoadedAt ? "Cached · refreshing" : "Loading capacity");
  try {
    const headers = { Authorization: `Bearer ${token}` };
    const [response, errorsResponse] = await Promise.all([
      fetch(apiUrl("/admin/providers/capacity"), { cache: "no-store", headers }),
      fetch(apiUrl("/admin/errors?limit=1"), { cache: "no-store", headers }),
    ]);
    const [payload, errorsPayload] = await Promise.all([
      response.json().catch(() => null),
      errorsResponse.json().catch(() => null),
    ]);
    if (!response.ok || !payload) {
      renderPromptCacheWarnings();
      if (providerCapacityLoadedAt) {
        setBadge(providerCapacityBadge, "unknown", "Cached · refresh unavailable");
        providerCapacityUpdated.textContent = "Cached · refresh unavailable";
        return false;
      }
      setBadge(providerCapacityBadge, "bad", payload?.error?.message ?? "Capacity unavailable");
      providerCapacityUpdated.textContent = "Snapshot unavailable";
      return false;
    }
    if (!adminAccessState.isAdmin || requestEpoch !== adminCacheEpoch || token !== getAdminToken()) return false;
    renderPromptCacheWarnings(payload.prompt_cache_warnings);
    renderProviderCapacity(
      payload,
      errorsResponse.ok && Array.isArray(errorsPayload?.five_xx_buckets) ? errorsPayload.five_xx_buckets : []
    );
    providerCapacityLoadedAt = Date.now();
    return true;
  } catch {
    renderPromptCacheWarnings();
    if (providerCapacityLoadedAt) {
      setBadge(providerCapacityBadge, "unknown", "Cached · offline");
      providerCapacityUpdated.textContent = "Cached · offline";
      return false;
    }
    setBadge(providerCapacityBadge, "bad", "Offline");
    providerCapacityUpdated.textContent = "Snapshot unavailable";
    return false;
  } finally {
    providerCapacityLoading = false;
  }
};

const scheduleProviderCapacityChartResize = () => {
  if (capacityChartResizeFrame) return;
  capacityChartResizeFrame = globalThis.requestAnimationFrame(() => {
    capacityChartResizeFrame = 0;
    if (currentAdminView !== "analytics" || !latestProviderCapacityChartState) return;
    renderProviderCapacityChart(
      latestProviderCapacityChartState.snapshot,
      latestProviderCapacityChartState.sources,
      latestProviderCapacityChartState.fiveXxBuckets
    );
  });
};

globalThis.addEventListener("resize", scheduleProviderCapacityChartResize);

const SUBSCRIPTION_PROVIDERS = [
  { id: "codex", label: "Codex", accountLabel: "Codex" },
  { id: "claude_code", label: "Claude Code", accountLabel: "Claude Code" },
  { id: "gemini", label: "Google Antigravity (Gemini)", accountLabel: "Antigravity" },
];
const SUBSCRIPTION_PROVIDER_BY_ID = new Map(SUBSCRIPTION_PROVIDERS.map((provider) => [provider.id, provider]));

const subscriptionProviderMeta = (providerId) =>
  SUBSCRIPTION_PROVIDER_BY_ID.get(providerId) ?? {
    id: providerId,
    label: providerId,
    accountLabel: providerId,
  };

let latestSubscriptions = null;
let latestClaudeAdminState = null;
let subscriptionsLoading = false;
let subscriptionsLoadedAt = 0;
let subscriptionsLoadId = 0;
let subscriptionsError = "";
let subscriptionsController = null;
let claudeAdminLoading = false;
let claudeAdminLoadId = 0;
let claudeAccessDirty = false;
let claudeAccessDraft = "";
const subscriptionBusy = new Set();
const subscriptionAddOpen = new Set();
let claudeAccessOpen = false;

const subscriptionProviderData = (providerId) => latestSubscriptions?.providers?.[providerId] ?? null;
const subscriptionAccounts = (providerId) => {
  const accounts = subscriptionProviderData(providerId)?.accounts;
  return Array.isArray(accounts)
    ? accounts.filter((account) => account && typeof account === "object" && typeof account.account_id === "string")
    : [];
};
const subscriptionAccountById = (providerId, accountId) =>
  subscriptionAccounts(providerId).find((account) => account.account_id === accountId) ?? null;
const subscriptionAccountLabel = (providerId, account) => {
  const label = typeof account?.label === "string" ? account.label.trim() : "";
  if (label) return label;
  const id = typeof account?.account_id === "string" ? account.account_id : "";
  return id ? `${subscriptionProviderMeta(providerId).accountLabel} ${id.slice(0, 8)}` : subscriptionProviderMeta(providerId).accountLabel;
};
const subscriptionSelectionIdProvider = (selectionId) => {
  if (typeof selectionId !== "string") return "";
  for (const provider of SUBSCRIPTION_PROVIDERS) {
    if (selectionId.startsWith(`${provider.id}:`)) return provider.id;
  }
  return "";
};
const claudeCredentialSourceLabel = (source) => {
  if (source === "kv") return "Gateway settings";
  if (source === "CLAUDE_API_KEY") return "Environment · CLAUDE_API_KEY";
  if (source === "CLAUDE_CODE_OAUTH_TOKEN") return "Environment · CLAUDE_CODE_OAUTH_TOKEN";
  return source ? String(source) : "Not configured";
};

const subscriptionStatePresentation = (state) => {
  if (state === "active") return { state: "ok", label: "Active" };
  if (state === "standby") return { state: "unknown", label: "Standby" };
  if (state === "exhausted") return { state: "warning", label: "Exhausted" };
  if (state === "invalid") return { state: "bad", label: "Needs re-auth" };
  if (state === "expired") return { state: "bad", label: "Expired" };
  if (state === "disabled") return { state: "unknown", label: "Disabled" };
  return { state: "unknown", label: "Unknown" };
};
const subscriptionProviderPresentation = (provider) => {
  const accounts = Array.isArray(provider?.accounts) ? provider.accounts : [];
  if (accounts.length === 0) return { state: "unknown", label: "Not configured" };
  if (
    accounts.some((account) => account?.active === true && account?.state === "active") ||
    (accounts.length === 1 &&
      accounts[0]?.disabled !== true &&
      accounts[0]?.state !== "disabled" &&
      accounts[0]?.state !== "invalid" &&
      accounts[0]?.state !== "expired" &&
      accounts[0]?.state !== "exhausted")
  )
    return { state: "ok", label: "Active" };
  if (accounts.every((account) => account?.disabled === true)) return { state: "unknown", label: "Disabled" };
  if (accounts.some((account) => account?.state === "invalid")) return { state: "bad", label: "Needs re-auth" };
  if (accounts.some((account) => account?.state === "expired")) return { state: "bad", label: "Expired" };
  if (accounts.some((account) => account?.state === "exhausted")) return { state: "warning", label: "Exhausted" };
  return { state: "unknown", label: "Standby" };
};
const subscriptionDisplayActive = (account, accounts) =>
  account?.active === true ||
  (accounts.length === 1 &&
    account?.disabled !== true &&
    account?.state !== "disabled" &&
    account?.state !== "invalid" &&
    account?.state !== "expired" &&
    account?.state !== "exhausted");
const subscriptionDisplayState = (account, accounts) => {
  if (subscriptionDisplayActive(account, accounts)) return "active";
  return typeof account?.state === "string" ? account.state : "standby";
};

const subscriptionFact = (label, value) => {
  if (value === null || value === undefined || value === "") return null;
  const fact = document.createElement("span");
  fact.dataset.subscriptionFact = "";
  fact.textContent = `${label} ${value}`;
  return fact;
};

const appendSubscriptionFact = (container, label, value) => {
  const fact = subscriptionFact(label, value);
  if (fact) container.append(fact);
};

const renderAccessSubscriptions = () => {
  if (!accessSubscriptions) return;
  accessSubscriptions.replaceChildren();
  if (!latestSubscriptions) {
    const empty = document.createElement("p");
    empty.dataset.empty = "access-subscriptions";
    empty.textContent =
      subscriptionsError ||
      (subscriptionsLoading ? "Loading subscription accounts..." : "Subscription accounts are not loaded.");
    accessSubscriptions.append(empty);
    if (accessSubscriptionsUpdated)
      accessSubscriptionsUpdated.textContent = subscriptionsError
        ? "Unavailable"
        : subscriptionsLoading
          ? "Loading..."
          : "Not loaded";
    return;
  }
  for (const meta of SUBSCRIPTION_PROVIDERS) {
    const provider = subscriptionProviderData(meta.id);
    const accounts = subscriptionAccounts(meta.id);
    const active = accounts.find((account) => subscriptionDisplayActive(account, accounts)) ?? null;
    const row = document.createElement("div");
    row.dataset.accessSubscription = meta.id;
    row.setAttribute("role", "listitem");
    const head = document.createElement("div");
    head.dataset.authMeta = "";
    const label = document.createElement("span");
    label.dataset.authLabel = "";
    label.textContent = meta.label;
    const count = document.createElement("span");
    count.dataset.authValue = "";
    count.textContent = formatPlural(accounts.length, "account");
    head.append(label, count);
    const detail = document.createElement("div");
    detail.dataset.accessSubscriptionDetail = "";
    const summary = document.createElement("span");
    summary.textContent = accounts.length
      ? active
        ? `Active: ${subscriptionAccountLabel(meta.id, active)}`
        : `No active account · ${subscriptionAccountLabel(meta.id, accounts[0])}`
      : `No ${meta.accountLabel} accounts configured`;
    const badge = document.createElement("span");
    badge.dataset.badge = "";
    const presentation = subscriptionProviderPresentation(provider);
    setBadge(badge, presentation.state, presentation.label);
    detail.append(summary, badge);
    row.append(head, detail);
    accessSubscriptions.append(row);
  }
  if (accessSubscriptionsUpdated) {
    const generated = latestSubscriptions.generated_at_ms;
    accessSubscriptionsUpdated.textContent =
      typeof generated === "number" && Number.isFinite(generated)
        ? `Updated ${formatDate(generated)}`
        : subscriptionsError || "Loaded";
  }
};

const applySubscriptionAccountResponse = (providerId, account) => {
  if (!latestSubscriptions || typeof latestSubscriptions !== "object") {
    latestSubscriptions = { providers: {}, generated_at_ms: Date.now() };
  }
  if (!latestSubscriptions.providers || typeof latestSubscriptions.providers !== "object") {
    latestSubscriptions.providers = {};
  }
  if (!latestSubscriptions.providers[providerId] || typeof latestSubscriptions.providers[providerId] !== "object") {
    latestSubscriptions.providers[providerId] = { accounts: [], active_account_hash: null, generation: 0 };
  }
  const provider = latestSubscriptions.providers[providerId];
  if (!Array.isArray(provider.accounts)) provider.accounts = [];
  if (!account || typeof account.account_id !== "string") return;
  const index = provider.accounts.findIndex((entry) => entry?.account_id === account.account_id);
  if (index >= 0) provider.accounts[index] = { ...provider.accounts[index], ...account };
  else provider.accounts.push(account);
  if (account.active === true) {
    provider.active_account_hash = account.account_hash ?? null;
    for (const entry of provider.accounts) {
      if (entry === account || entry.account_id === account.account_id) continue;
      if (entry.active === true || entry.state === "active") {
        entry.active = false;
        if (entry.state === "active") entry.state = entry.disabled === true ? "disabled" : "standby";
      }
    }
  }
  latestSubscriptions.generated_at_ms = Date.now();
};

const removeSubscriptionAccountLocal = (providerId, account) => {
  const provider = subscriptionProviderData(providerId);
  if (!provider || !Array.isArray(provider.accounts) || !account) return;
  const removedId = account.account_id;
  const removedHash = account.account_hash;
  const removedSelectionId = account.selection_id;
  provider.accounts = provider.accounts.filter((entry) => entry?.account_id !== removedId);
  if (provider.active_account_hash === removedHash) {
    const promoted =
      provider.accounts.find((entry) => entry?.disabled !== true && entry?.state !== "disabled") ?? null;
    provider.active_account_hash = promoted?.account_hash ?? null;
    for (const entry of provider.accounts) {
      entry.active = promoted !== null && entry.account_id === promoted.account_id;
      if (entry.active && entry.state === "standby") entry.state = "active";
    }
  }
  if (typeof removedSelectionId === "string" && removedSelectionId) {
    providerSelection.delete(removedSelectionId);
    providersSavedSelection.delete(removedSelectionId);
  }
  latestSubscriptions.generated_at_ms = Date.now();
};

const applySubscriptionProviderResponse = (providerId, provider) => {
  if (!provider || typeof provider !== "object" || !Array.isArray(provider.accounts)) return;
  if (!latestSubscriptions || typeof latestSubscriptions !== "object") {
    latestSubscriptions = { providers: {}, generated_at_ms: Date.now() };
  }
  if (!latestSubscriptions.providers || typeof latestSubscriptions.providers !== "object") {
    latestSubscriptions.providers = {};
  }
  latestSubscriptions.providers[providerId] = {
    ...provider,
    accounts: provider.accounts.map((account) => (account && typeof account === "object" ? { ...account } : account)),
    active_account_hash:
      typeof provider.active_account_hash === "string" ? provider.active_account_hash : null,
    generation:
      typeof provider.generation === "number" && Number.isFinite(provider.generation) ? provider.generation : 0,
  };
  latestSubscriptions.generated_at_ms = Date.now();
};

const subscriptionOperationPath = (providerId, accountId = "", suffix = "") =>
  `/admin/subscriptions/${encodeURIComponent(providerId)}/accounts${accountId ? `/${encodeURIComponent(accountId)}` : ""}${suffix}`;

const runSubscriptionMutation = async ({
  providerId,
  accountId = "",
  suffix = "",
  method = "POST",
  body = null,
  busyKey,
  success,
  onApplied,
}) => {
  const key = busyKey || `${providerId}:${accountId || "add"}`;
  if (subscriptionBusy.has(key)) return null;
  subscriptionBusy.add(key);
  try {
    const token = getAdminToken();
    const response = await fetch(apiUrl(subscriptionOperationPath(providerId, accountId, suffix)), {
      method,
      headers: {
        Authorization: `Bearer ${token}`,
        ...(body ? { "Content-Type": "application/json" } : {}),
      },
      ...(body ? { body: JSON.stringify(body) } : {}),
      cache: "no-store",
    });
    const payload = await response.json().catch(() => null);
    if (!response.ok) {
      throw new Error(payload?.error?.message || payload?.error || `HTTP ${response.status}`);
    }
    if (!adminAccessState.isAdmin || token !== getAdminToken()) return null;
    if (onApplied) onApplied(payload);
    if (success) toast.success(success);
    renderSubscriptionManagement();
    renderAccessSubscriptions();
    if (providerSelectionLoadedAt > 0) renderProvidersPicker();
    if (method === "DELETE" && providerSelectionLoadedAt > 0 && !providersHasUnsavedChanges())
      void loadProviderSelection({ force: true });
    void loadSubscriptions({ force: true });
    return payload;
  } catch (error) {
    toast.error("Subscription action failed", { description: error.message });
    return null;
  } finally {
    subscriptionBusy.delete(key);
    renderSubscriptionManagement();
  }
};

const loadClaudeAdminState = async () => {
  if (claudeAdminLoading || !adminAccessState.isAdmin || !hasAdminCredential()) return false;
  const token = getAdminToken();
  const target = apiUrl("/admin/providers/claude-code/auth");
  const loadId = ++claudeAdminLoadId;
  claudeAdminLoading = true;
  try {
    const response = await fetch(target, {
      cache: "no-store",
      headers: { Authorization: `Bearer ${token}` },
    });
    const payload = await response.json().catch(() => null);
    if (
      loadId !== claudeAdminLoadId ||
      token !== getAdminToken() ||
      target !== apiUrl("/admin/providers/claude-code/auth")
    )
      return false;
    if (response.ok && payload?.data && typeof payload.data === "object") {
      latestClaudeAdminState = payload.data;
      renderSubscriptionManagement();
      return true;
    }
    return false;
  } catch {
    return false;
  } finally {
    if (loadId === claudeAdminLoadId) claudeAdminLoading = false;
  }
};

const loadSubscriptions = async ({ force = false } = {}) => {
  if (subscriptionsLoading && !force) return false;
  const token = getAdminToken();
  if (!adminAccessState.isAdmin || (!token && !hasAdminCredential())) {
    latestSubscriptions = null;
    subscriptionsError = "Sign in to load subscription accounts.";
    renderAccessSubscriptions();
    renderSubscriptionManagement();
    return false;
  }
  if (subscriptionsController) subscriptionsController.abort();
  const request = new AbortController();
  subscriptionsController = request;
  const loadId = ++subscriptionsLoadId;
  subscriptionsLoading = true;
  subscriptionsError = "";
  if (!latestSubscriptions) {
    accessSubscriptionsUpdated.textContent = "Loading...";
    renderAccessSubscriptions();
    renderSubscriptionManagement();
  }
  try {
    const response = await fetch(apiUrl("/admin/subscriptions"), {
      cache: "no-store",
      headers: { Authorization: `Bearer ${token}` },
      signal: request.signal,
    });
    const payload = await response.json().catch(() => null);
    if (loadId !== subscriptionsLoadId || request.signal.aborted || token !== getAdminToken()) return false;
    if (!response.ok || !payload || typeof payload.providers !== "object" || !payload.providers) {
      throw new Error(payload?.error?.message || payload?.error || `HTTP ${response.status}`);
    }
    latestSubscriptions = payload;
    subscriptionsLoadedAt = Date.now();
    subscriptionsError = "";
    renderAccessSubscriptions();
    renderSubscriptionManagement();
    if (providerSelectionLoadedAt > 0) renderProvidersPicker();
    if (currentAdminView === "analytics" && subscriptionAccounts("gemini").length === 0) renderGeminiQuota(null);
    if (subscriptionManagement && currentAdminView === "providers") void loadClaudeAdminState();
    return true;
  } catch (error) {
    if (loadId !== subscriptionsLoadId || request.signal.aborted) return false;
    subscriptionsError = error?.message || "Subscription accounts are unavailable.";
    renderAccessSubscriptions();
    renderSubscriptionManagement();
    return false;
  } finally {
    if (subscriptionsController === request) subscriptionsController = null;
    if (loadId === subscriptionsLoadId) subscriptionsLoading = false;
  }
};

const subscriptionAddForm = (providerId) => {
  const meta = subscriptionProviderMeta(providerId);
  const details = document.createElement("details");
  details.dataset.subscriptionAdd = providerId;
  details.open = subscriptionAddOpen.has(providerId);
  const summary = document.createElement("summary");
  summary.textContent = `Add ${meta.accountLabel} account`;
  const form = document.createElement("form");
  form.dataset.subscriptionAddForm = providerId;
  form.autocomplete = "off";
  const grid = document.createElement("div");
  grid.dataset.subscriptionForm = "";

  const field = (labelText, input, help) => {
    const wrapper = document.createElement("label");
    wrapper.dataset.field = "";
    const label = document.createElement("span");
    label.dataset.label = "";
    label.textContent = labelText;
    wrapper.append(label, input);
    if (help) {
      const note = document.createElement("small");
      note.dataset.fieldHelp = "";
      note.textContent = help;
      wrapper.append(note);
    }
    return wrapper;
  };
  const textInput = (name, { type = "text", placeholder = "", autocomplete = "off" } = {}) => {
    const input = document.createElement("input");
    input.name = name;
    input.type = type;
    input.placeholder = placeholder;
    input.autocomplete = autocomplete;
    input.spellcheck = false;
    if (type === "password") input.inputMode = "text";
    return input;
  };

  if (providerId === "codex") {
    const auth = document.createElement("textarea");
    auth.name = "auth_json";
    auth.rows = 4;
    auth.autocomplete = "off";
    auth.spellcheck = false;
    auth.required = true;
    auth.placeholder = '{ "tokens": { "access_token": "...", "refresh_token": "...", "account_id": "..." } }';
    grid.append(
      field("Codex auth.json", auth, "Paste a Codex auth.json. The credential is stored on the gateway.")
    );
  } else if (providerId === "claude_code") {
    grid.append(
      field(
        "Credential",
        textInput("credential", { type: "password", placeholder: "sk-ant-..." }),
        "Anthropic Console API key or Claude Code OAuth token. Importing does not grant access."
      ),
      field("Local label (optional)", textInput("label", { placeholder: "Team account" })),
      field("Workspace id (optional)", textInput("workspace_id", { placeholder: "wrkspc_..." }))
    );
  } else if (providerId === "gemini") {
    const credentialDocument = document.createElement("textarea");
    credentialDocument.name = "credential_json";
    credentialDocument.rows = 4;
    credentialDocument.autocomplete = "off";
    credentialDocument.spellcheck = false;
    credentialDocument.placeholder =
      '{"account_id":"gemini-main","access_token":"...","refresh_token":"...","oauth_client_id":"...","oauth_client_secret":"...","expiry_ms":0,"label":"Gemini"}';
    grid.append(
      field(
        "Credential document (JSON)",
        credentialDocument,
        "Paste one Antigravity credential JSON. JSON takes precedence over the fields below."
      ),
      field(
        "Access token",
        textInput("access_token", { type: "password" }),
        "Stored by the gateway; account views do not display it."
      ),
      field("Refresh token (optional)", textInput("refresh_token", { type: "password" })),
      field(
        "OAuth client id (optional)",
        textInput("oauth_client_id", { placeholder: "client.apps.googleusercontent.com" })
      ),
      field("OAuth client secret (optional)", textInput("oauth_client_secret", { type: "password" })),
      field("Expiry (optional)", textInput("expiry_ms", { placeholder: "Unix milliseconds" })),
      field("Local label (optional)", textInput("label", { placeholder: "Antigravity account" }))
    );
  }

  const actions = document.createElement("div");
  actions.dataset.actionRow = "";
  const submit = document.createElement("button");
  submit.type = "submit";
  submit.dataset.variant = "primary";
  submit.textContent = "Add account";
  actions.append(submit);
  form.append(grid, actions);
  details.append(summary, form);
  return details;
};

const claudeAccessPolicy = () => {
  const details = document.createElement("details");
  details.dataset.subscriptionAccessPolicy = "";
  details.open = claudeAccessOpen || claudeAccessDirty;
  const summary = document.createElement("summary");
  summary.textContent = "Access policy";
  const body = document.createElement("div");
  body.dataset.subscriptionAccessBody = "";
  const help = document.createElement("p");
  help.dataset.fieldHelp = "";
  help.textContent = "Applies to all Claude Code access. An empty list denies every API key.";
  const input = document.createElement("textarea");
  input.rows = 3;
  input.dataset.claudeAccessInput = "";
  input.autocomplete = "off";
  input.spellcheck = false;
  input.placeholder = "One non-secret key ID per line";
  const access = latestClaudeAdminState?.access;
  input.value = claudeAccessDirty
    ? claudeAccessDraft
    : Array.isArray(access?.allowed_key_ids)
      ? access.allowed_key_ids.join("\n")
      : "";
  const source = document.createElement("p");
  source.dataset.fieldHelp = "";
  source.textContent = access
    ? `${access.source === "kv" ? "Managed here" : "Set by environment"} · ${
        access.allowed_key_ids?.length ?? 0
      } allowed key IDs.`
    : latestClaudeAdminState
      ? "Access policy unavailable."
      : "Loading access policy...";
  const actions = document.createElement("div");
  actions.dataset.actionRow = "";
  const save = document.createElement("button");
  save.type = "button";
  save.dataset.subscriptionAction = "save-claude-access";
  save.textContent = "Save access";
  save.disabled = !access || subscriptionBusy.has("claude_code:access");
  actions.append(save);
  body.append(help, input, source, actions);
  details.append(summary, body);
  return details;
};

const subscriptionAccountRow = (providerId, account, accounts) => {
  const row = document.createElement("div");
  row.dataset.subscriptionAccount = "";
  row.dataset.accountId = account.account_id;
  row.dataset.accountHash = account.account_hash ?? "";
  const active = subscriptionDisplayActive(account, accounts);
  const state = subscriptionDisplayState(account, accounts);
  row.dataset.state = state;
  row.dataset.active = active ? "true" : "false";
  row.setAttribute("role", "listitem");

  const head = document.createElement("div");
  head.dataset.subscriptionAccountHead = "";
  const identity = document.createElement("div");
  identity.dataset.subscriptionIdentity = "";
  const title = document.createElement("strong");
  title.textContent = subscriptionAccountLabel(providerId, account);
  if (active) {
    const marker = document.createElement("span");
    marker.dataset.activeMarker = "";
    marker.setAttribute("aria-label", "Active account");
    marker.title = "Active account";
    marker.textContent = "●";
    title.prepend(marker);
  }
  const hint = document.createElement("span");
  hint.dataset.subscriptionHint = "";
  hint.textContent = account.hint ? `Key ${account.hint}` : "No credential preview";
  identity.append(title, hint);
  const stateBadge = document.createElement("span");
  stateBadge.dataset.badge = "";
  if (active) stateBadge.dataset.activeMarker = "";
  const presentation = subscriptionStatePresentation(state);
  setBadge(stateBadge, presentation.state, presentation.label);
  head.append(identity, stateBadge);

  const facts = document.createElement("div");
  facts.dataset.subscriptionFacts = "";
  const optionalDate = (value) =>
    typeof value === "number" && Number.isFinite(value) && value > 0 ? formatDate(value) : "";
  appendSubscriptionFact(facts, "Expires", optionalDate(account.expires_at_ms));
  appendSubscriptionFact(facts, "Retry", optionalDate(account.retry_at_ms));
  appendSubscriptionFact(facts, "Workspace", account.workspace_id);
  appendSubscriptionFact(facts, "Reason", account.reason);
  appendSubscriptionFact(facts, "Source", account.source);
  appendSubscriptionFact(facts, "Updated", optionalDate(account.updated_at_ms));

  const actions = document.createElement("div");
  actions.dataset.subscriptionActions = "";
  const route = document.createElement("label");
  route.dataset.check = "";
  const routeLabel = document.createElement("span");
  routeLabel.textContent = "Routing";
  const routeInput = document.createElement("input");
  routeInput.type = "checkbox";
  routeInput.dataset.subscriptionRoute = account.selection_id;
  const inherited = providerSelection.has(providerId);
  routeInput.checked = inherited || providerSelection.has(account.selection_id);
  routeInput.disabled = providerSelectionLoadedAt === 0 || subscriptionBusy.has(`${providerId}:routing`);
  routeInput.setAttribute("aria-label", `Route to ${subscriptionAccountLabel(providerId, account)}`);
  route.append(routeLabel, routeInput);
  if (inherited) {
    const note = document.createElement("small");
    note.textContent = "All accounts";
    route.append(note);
  }
  actions.append(route);

  if (account.can_refresh === true) {
    const refresh = document.createElement("button");
    refresh.type = "button";
    refresh.dataset.subscriptionAction = "refresh";
    refresh.dataset.providerId = providerId;
    refresh.dataset.accountId = account.account_id;
    refresh.textContent = "Refresh";
    refresh.disabled = subscriptionBusy.has(`${providerId}:${account.account_id}:refresh`);
    actions.append(refresh);
  }
  if (accounts.length > 1 && !active && account.disabled !== true) {
    const activate = document.createElement("button");
    activate.type = "button";
    activate.dataset.subscriptionAction = "activate";
    activate.dataset.providerId = providerId;
    activate.dataset.accountId = account.account_id;
    activate.dataset.accountHash = account.account_hash ?? "";
    activate.textContent = "Make active";
    activate.disabled = subscriptionBusy.has(`${providerId}:${account.account_id}:activate`);
    actions.append(activate);
  }
  const disabled = document.createElement("button");
  disabled.type = "button";
  disabled.dataset.subscriptionAction = account.disabled === true ? "enable" : "disable";
  disabled.dataset.providerId = providerId;
  disabled.dataset.accountId = account.account_id;
  disabled.dataset.accountHash = account.account_hash ?? "";
  disabled.textContent = account.disabled === true ? "Enable" : "Disable";
  disabled.disabled = subscriptionBusy.has(`${providerId}:${account.account_id}:enabled`);
  actions.append(disabled);
  const remove = document.createElement("button");
  remove.type = "button";
  remove.dataset.subscriptionAction = "remove";
  remove.dataset.providerId = providerId;
  remove.dataset.accountId = account.account_id;
  remove.dataset.accountLabel = subscriptionAccountLabel(providerId, account);
  remove.textContent = "Remove";
  remove.disabled = subscriptionBusy.has(`${providerId}:${account.account_id}:remove`);
  actions.append(remove);
  if (providerId === "claude_code") {
    const clearGuards = document.createElement("button");
    clearGuards.type = "button";
    clearGuards.dataset.subscriptionAction = "clear-guards";
    clearGuards.dataset.providerId = providerId;
    clearGuards.dataset.accountId = account.account_id;
    clearGuards.textContent = "Clear guards";
    clearGuards.disabled = subscriptionBusy.has(`${providerId}:${account.account_id}:clear-guards`);
    actions.append(clearGuards);
  }

  row.append(head, facts, actions);
  return row;
};

const subscriptionStaleRow = (providerId, selectionId) => {
  const row = document.createElement("div");
  row.dataset.subscriptionStale = providerId;
  row.dataset.selectionId = selectionId;
  row.setAttribute("role", "listitem");
  const body = document.createElement("div");
  body.dataset.subscriptionIdentity = "";
  const title = document.createElement("strong");
  title.textContent = "Removed account";
  const hint = document.createElement("span");
  hint.dataset.subscriptionHint = "";
  hint.textContent = `Saved routing reference ${selectionId}`;
  body.append(title, hint);
  const badge = document.createElement("span");
  badge.dataset.badge = "";
  setBadge(badge, "unknown", "Removed");
  const actions = document.createElement("div");
  actions.dataset.subscriptionActions = "";
  const remove = document.createElement("button");
  remove.type = "button";
  remove.dataset.removeStaleSelection = selectionId;
  remove.textContent = "Remove from selection";
  actions.append(remove);
  row.append(body, badge, actions);
  return row;
};

const subscriptionFormProviderId = (form) =>
  form.dataset.subscriptionAddForm || form.dataset.subscriptionEditForm || "";

const subscriptionFormFieldKey = (providerId, control) => {
  const field = control.name || control.dataset.fieldKey || "";
  return field ? `${providerId}\u0000${field}` : "";
};

/** Preserve an open add/edit form while a background render replaces its DOM. */
const captureSubscriptionFormDrafts = () => {
  const drafts = new Map();
  if (!subscriptionManagement) return drafts;
  for (const details of subscriptionManagement.querySelectorAll("details[open]")) {
    const form = details.querySelector("form[data-subscription-add-form], form[data-subscription-edit-form]");
    if (!(form instanceof HTMLFormElement)) continue;
    const providerId = subscriptionFormProviderId(form);
    if (!providerId) continue;
    for (const control of form.querySelectorAll("input, select, textarea")) {
      if (!(control instanceof HTMLInputElement || control instanceof HTMLSelectElement || control instanceof HTMLTextAreaElement))
        continue;
      if (control instanceof HTMLInputElement && control.type === "file") continue;
      const key = subscriptionFormFieldKey(providerId, control);
      if (!key) continue;
      drafts.set(key, {
        value: control.value,
        checked: control instanceof HTMLInputElement ? control.checked : undefined,
      });
    }
  }
  return drafts;
};

const restoreSubscriptionFormDrafts = (drafts) => {
  if (!subscriptionManagement || drafts.size === 0) return;
  for (const form of subscriptionManagement.querySelectorAll(
    "form[data-subscription-add-form], form[data-subscription-edit-form]"
  )) {
    if (!(form instanceof HTMLFormElement)) continue;
    const providerId = subscriptionFormProviderId(form);
    if (!providerId) continue;
    for (const control of form.querySelectorAll("input, select, textarea")) {
      if (!(control instanceof HTMLInputElement || control instanceof HTMLSelectElement || control instanceof HTMLTextAreaElement))
        continue;
      if (control instanceof HTMLInputElement && control.type === "file") continue;
      const key = subscriptionFormFieldKey(providerId, control);
      const draft = key ? drafts.get(key) : null;
      if (!draft) continue;
      control.value = draft.value;
      if (control instanceof HTMLInputElement && typeof draft.checked === "boolean") control.checked = draft.checked;
    }
  }
};

const renderSubscriptionManagement = () => {
  if (!subscriptionManagement) return;
  const openAdd = new Set(
    Array.from(subscriptionManagement.querySelectorAll("details[data-subscription-add][open]"))
      .map((details) => details.dataset.subscriptionAdd)
      .filter(Boolean)
  );
  for (const providerId of openAdd) subscriptionAddOpen.add(providerId);
  const accessOpen = subscriptionManagement.querySelector("details[data-subscription-access-policy]")?.open === true;
  if (claudeAccessDirty || accessOpen) claudeAccessOpen = true;
  const formDrafts = captureSubscriptionFormDrafts();
  subscriptionManagement.replaceChildren();
  if (!latestSubscriptions) {
    const empty = document.createElement("p");
    empty.dataset.empty = "subscriptions";
    empty.textContent =
      subscriptionsError || (adminAccessState.isAdmin ? "Loading subscription accounts…" : "Sign in to manage subscriptions.");
    subscriptionManagement.append(empty);
    return;
  }
  for (const meta of SUBSCRIPTION_PROVIDERS) {
    const provider = subscriptionProviderData(meta.id);
    const accounts = subscriptionAccounts(meta.id);
    const section = document.createElement("section");
    section.dataset.subscriptionProvider = meta.id;
    const header = document.createElement("header");
    const heading = document.createElement("div");
    heading.dataset.subscriptionHeading = "";
    const title = document.createElement("h3");
    title.textContent = meta.label;
    const badges = document.createElement("div");
    badges.dataset.subscriptionBadges = "";
    const count = document.createElement("span");
    count.dataset.badge = "";
    count.dataset.subscriptionCount = "";
    setBadge(count, "unknown", formatPlural(accounts.length, "account"));
    const expected = document.createElement("span");
    expected.dataset.badge = "";
    expected.dataset.subscriptionExpected = "";
    const expectedState = subscriptionProviderPresentation(provider);
    setBadge(expected, expectedState.state, expectedState.label);
    badges.append(count, expected);
    heading.append(title, badges);
    header.append(heading);
    const add = document.createElement("div");
    add.dataset.subscriptionAddWrap = "";
    add.append(subscriptionAddForm(meta.id));
    header.append(add);

    const list = document.createElement("div");
    list.dataset.subscriptionAccounts = "";
    list.setAttribute("role", "list");
    if (accounts.length === 0) {
      const empty = document.createElement("p");
      empty.dataset.subscriptionEmpty = meta.id;
      empty.textContent = `No ${meta.accountLabel} accounts configured`;
      empty.setAttribute("role", "listitem");
      list.append(empty);
    } else {
      const ordered = [...accounts].sort(
        (left, right) =>
          Number(subscriptionDisplayActive(right, accounts) === true) -
            Number(subscriptionDisplayActive(left, accounts) === true) ||
          subscriptionAccountLabel(meta.id, left).localeCompare(subscriptionAccountLabel(meta.id, right))
      );
      for (const account of ordered) list.append(subscriptionAccountRow(meta.id, account, accounts));
    }
    const liveIds = new Set(accounts.map((account) => account.selection_id).filter(Boolean));
    const stale = new Set(
      [...providerSelection].filter(
        (selectionId) => subscriptionSelectionIdProvider(selectionId) === meta.id && !liveIds.has(selectionId)
      )
    );
    for (const selectionId of [...stale].sort()) list.append(subscriptionStaleRow(meta.id, selectionId));

    section.append(header, list);
    if (meta.id === "claude_code") section.append(claudeAccessPolicy());
    subscriptionManagement.append(section);
  }
  restoreSubscriptionFormDrafts(formDrafts);
};

const saveClaudeAccessPolicy = async () => {
  if (subscriptionBusy.has("claude_code:access")) return;
  const input = subscriptionManagement.querySelector("[data-claude-access-input]");
  if (input instanceof HTMLTextAreaElement) claudeAccessDraft = input.value;
  const allowedKeyIds = [
    ...new Set(
      claudeAccessDraft
        .split(/[\n,]/)
        .map((value) => value.trim())
        .filter(Boolean)
    ),
  ];
  subscriptionBusy.add("claude_code:access");
  renderSubscriptionManagement();
  try {
    const response = await fetch(apiUrl("/admin/providers/claude-code/access"), {
      method: "POST",
      headers: { "Content-Type": "application/json", Authorization: `Bearer ${getAdminToken()}` },
      body: JSON.stringify({ allowed_key_ids: allowedKeyIds }),
    });
    const payload = await response.json().catch(() => null);
    if (!response.ok) throw new Error(payload?.error?.message || `HTTP ${response.status}`);
    latestClaudeAdminState = {
      ...(latestClaudeAdminState && typeof latestClaudeAdminState === "object" ? latestClaudeAdminState : {}),
      access: payload?.data ?? { source: "kv", allowed_key_ids: allowedKeyIds },
    };
    claudeAccessDirty = false;
    claudeAccessDraft = "";
    toast.success(allowedKeyIds.length ? "Access policy saved." : "Access policy saved: everyone denied.");
  } catch (error) {
    toast.error("Access policy save failed", { description: error.message });
  } finally {
    subscriptionBusy.delete("claude_code:access");
    renderSubscriptionManagement();
  }
};

const clearClaudeSubscriptionGuards = async (accountId) => {
  const key = `claude_code:${accountId}:clear-guards`;
  if (subscriptionBusy.has(key)) return;
  const legacyAccount = Array.isArray(latestClaudeAdminState?.accounts)
    ? latestClaudeAdminState.accounts.find((entry) => entry?.account_id === accountId)
    : null;
  const accountCohortId = legacyAccount?.account_cohort_id;
  if (typeof accountCohortId !== "string" || !accountCohortId) {
    toast.error("Clear guards unavailable", {
      description: "Refresh the Claude account, then try again.",
    });
    return;
  }
  subscriptionBusy.add(key);
  renderSubscriptionManagement();
  try {
    const response = await fetch(apiUrl("/admin/providers/claude-code/quota/clear"), {
      method: "POST",
      headers: { "Content-Type": "application/json", Authorization: `Bearer ${getAdminToken()}` },
      body: JSON.stringify({ account_id: accountId, account_cohort_id: accountCohortId }),
    });
    const payload = await response.json().catch(() => null);
    if (!response.ok) throw new Error(payload?.error?.message || `HTTP ${response.status}`);
    toast.success("Guards cleared; observed utilization is not reset.");
    void loadSubscriptions({ force: true });
  } catch (error) {
    toast.error("Clear guards failed", { description: error.message });
  } finally {
    subscriptionBusy.delete(key);
    renderSubscriptionManagement();
  }
};

subscriptionManagement.addEventListener("toggle", (event) => {
  const details = event.target;
  if (!(details instanceof HTMLDetailsElement)) return;
  if (details.dataset.subscriptionAdd) {
    if (details.open) subscriptionAddOpen.add(details.dataset.subscriptionAdd);
    else subscriptionAddOpen.delete(details.dataset.subscriptionAdd);
  }
  if (details.dataset.subscriptionAccessPolicy !== undefined) claudeAccessOpen = details.open;
}, true);

subscriptionManagement.addEventListener("input", (event) => {
  const input = event.target;
  if (input instanceof HTMLTextAreaElement && input.dataset.claudeAccessInput !== undefined) {
    claudeAccessDirty = true;
    claudeAccessDraft = input.value;
  }
});

subscriptionManagement.addEventListener("change", (event) => {
  const input = event.target;
  if (!(input instanceof HTMLInputElement) || typeof input.dataset.subscriptionRoute !== "string") return;
  const selectionId = input.dataset.subscriptionRoute;
  const providerId = subscriptionSelectionIdProvider(selectionId);
  if (!providerId) return;
  if (typeof setSubscriptionChecked === "function") {
    markProviderSelectionEdited();
    setSubscriptionChecked(selectionId, input.checked);
    renderProvidersPicker();
    renderSubscriptionManagement();
  }
});

subscriptionManagement.addEventListener("click", (event) => {
  const button = event.target instanceof Element ? event.target.closest("button") : null;
  if (!button) return;
  if (button.dataset.removeStaleSelection) {
    const selectionId = button.dataset.removeStaleSelection;
    // Keep the saved copy until the POST succeeds so this is a real unsaved
    // removal, not a local no-op that leaves the stale id on the server.
    providerSelection.delete(selectionId);
    markProviderSelectionEdited();
    renderProvidersPicker();
    renderSubscriptionManagement();
    if (typeof saveProviderSelection === "function") void saveProviderSelection({ allowClear: true });
    return;
  }
  const action = button.dataset.subscriptionAction;
  if (!action) return;
  if (action === "save-claude-access") {
    void saveClaudeAccessPolicy();
    return;
  }
  const providerId = button.dataset.providerId;
  const accountId = button.dataset.accountId;
  if (!providerId || !accountId) return;
  const account = subscriptionAccountById(providerId, accountId);
  if (!account) return;
  if (action === "refresh") {
    void runSubscriptionMutation({
      providerId,
      accountId,
      suffix: "/refresh",
      busyKey: `${providerId}:${accountId}:refresh`,
      success: "Account refreshed.",
    });
    return;
  }
  if (action === "activate") {
    void runSubscriptionMutation({
      providerId,
      accountId,
      suffix: "/activate",
      busyKey: `${providerId}:${accountId}:activate`,
      success: "Active account selected.",
      onApplied: (payload) => applySubscriptionProviderResponse(providerId, payload?.provider),
    });
    return;
  }
  if (action === "disable" || action === "enable") {
    const disabled = action === "disable";
    void runSubscriptionMutation({
      providerId,
      accountId,
      suffix: "/enabled",
      busyKey: `${providerId}:${accountId}:enabled`,
      body: { disabled },
      success: disabled ? "Account disabled." : "Account enabled.",
      onApplied: (payload) => applySubscriptionProviderResponse(providerId, payload?.provider),
    });
    return;
  }
  if (action === "remove") {
    const label = button.dataset.accountLabel || subscriptionAccountLabel(providerId, account);
    if (!globalThis.confirm(`Remove ${label}? Its credential is removed from the gateway.`)) return;
    void runSubscriptionMutation({
      providerId,
      accountId,
      method: "DELETE",
      busyKey: `${providerId}:${accountId}:remove`,
      success: "Account removed.",
      onApplied: (payload) => {
        removeSubscriptionAccountLocal(providerId, account);
        for (const selectionId of Array.isArray(payload?.stale_selection_ids) ? payload.stale_selection_ids : []) {
          if (typeof selectionId !== "string" || !selectionId) continue;
          providerSelection.add(selectionId);
          providersSavedSelection.add(selectionId);
        }
      },
    });
    return;
  }
  if (action === "clear-guards") {
    void clearClaudeSubscriptionGuards(accountId);
  }
});

subscriptionManagement.addEventListener("submit", (event) => {
  const form = event.target;
  if (!(form instanceof HTMLFormElement) || !form.dataset.subscriptionAddForm) return;
  event.preventDefault();
  const providerId = form.dataset.subscriptionAddForm;
  const data = new FormData(form);
  const field = (name) => String(data.get(name) ?? "").trim();
  let body;
  let busyKey;
  if (providerId === "codex") {
    let auth;
    try {
      auth = JSON.parse(field("auth_json"));
    } catch {
      toast.error("Invalid Codex auth.json", { description: "Paste the complete JSON object." });
      return;
    }
    if (!auth || typeof auth !== "object" || Array.isArray(auth)) {
      toast.error("Invalid Codex auth.json", { description: "The auth payload must be a JSON object." });
      return;
    }
    body = { auth };
    busyKey = "codex:add";
  } else if (providerId === "claude_code") {
    const credential = field("credential");
    if (!credential) {
      toast.error("Credential required", { description: "Paste a Claude Code OAuth token or Anthropic API key." });
      return;
    }
    body = { credential };
    if (field("label")) body.label = field("label");
    if (field("workspace_id")) body.workspace_id = field("workspace_id");
    busyKey = "claude_code:add";
  } else if (providerId === "gemini") {
    const credentialDocument = field("credential_json");
    if (credentialDocument) {
      let credential;
      try {
        credential = JSON.parse(credentialDocument);
      } catch {
        toast.error("Invalid Gemini credential document", { description: "Paste one complete JSON object." });
        return;
      }
      if (!credential || typeof credential !== "object" || Array.isArray(credential)) {
        toast.error("Invalid Gemini credential document", { description: "The credential payload must be a JSON object." });
        return;
      }
      body = credential;
      busyKey = "gemini:add";
    } else {
    const accessToken = field("access_token");
    if (!accessToken) {
      toast.error("Access token required", { description: "Paste an Antigravity access token." });
      return;
    }
    body = { access_token: accessToken };
    if (field("refresh_token")) body.refresh_token = field("refresh_token");
    if (field("oauth_client_id")) body.oauth_client_id = field("oauth_client_id");
    if (field("oauth_client_secret")) body.oauth_client_secret = field("oauth_client_secret");
    if (field("label")) body.label = field("label");
    if (field("expiry_ms")) {
      const expiry = Number(field("expiry_ms"));
      if (!Number.isFinite(expiry) || expiry <= 0) {
        toast.error("Invalid expiry", { description: "Expiry must be Unix milliseconds." });
        return;
      }
      body.expiry_ms = expiry;
    }
    busyKey = "gemini:add";
    }
  } else {
    return;
  }
  const submit = form.querySelector('button[type="submit"]');
  if (submit instanceof HTMLButtonElement) submit.disabled = true;
  void runSubscriptionMutation({
    providerId,
    busyKey,
    body,
    success: "Account saved.",
    onApplied: (payload) => {
      applySubscriptionAccountResponse(providerId, payload?.account);
      form.reset();
      const details = Array.from(subscriptionManagement?.querySelectorAll("details[data-subscription-add]") ?? []).find(
        (entry) => entry.dataset.subscriptionAdd === providerId
      );
      if (details) details.open = false;
      subscriptionAddOpen.delete(providerId);
    },
  }).finally(() => {
    if (submit instanceof HTMLButtonElement) submit.disabled = false;
  });
});

const loadProviders = async () => {
  if (providersLoading) return;
  void loadClaudeAdminState();
  const token = getAdminToken();
  if (!adminAccessState.isAdmin || !hasAdminCredential()) {
    return;
  }
  const loadId = ++providersLoadId;
  const settingsTarget = apiUrl("/admin/providers");
  const settingsRevision = codexResetSettingsRevision;
  const overageRevision = codexOverageSettingsRevision;
  providersLoading = true;
  try {
    const response = await fetch(apiUrl("/admin/providers"), {
      cache: "no-store",
      headers: { Authorization: `Bearer ${token}` },
    });
    const payload = await response.json().catch(() => null);
    if (loadId !== providersLoadId) return;
    if (!response.ok || !payload) {
      if (providersLoadedAt) {
        if (latestProviderCapacityChartState?.sources) {
          renderProviderCapacityList(
            latestProviderCapacityChartState.sources,
            latestProviderCapacityChartState.claude,
            latestProviderCapacityChartState.claudeAccounts
          );
        }
        return;
      }
      latestProviderHealth = null;
      if (latestProviderCapacityChartState?.sources) {
        renderProviderCapacityList(
          latestProviderCapacityChartState.sources,
          latestProviderCapacityChartState.claude,
          latestProviderCapacityChartState.claudeAccounts
        );
      }
      return;
    }
    const settingsResponse = await fetch(apiUrl("/admin/providers/codex/banked-resets"), {
      cache: "no-store",
      headers: { Authorization: "Bearer " + token },
    });
    const settingsPayload = await settingsResponse.json().catch(() => null);
    if (loadId !== providersLoadId || token !== getAdminToken() || settingsTarget !== apiUrl("/admin/providers")) {
      return;
    }
    if (settingsRevision === codexResetSettingsRevision && codexResetSaving.size === 0) {
      // A transient refresh failure must never blank the list: keep the last
      // good settings until a successful read replaces them.
      if (settingsResponse.ok && Array.isArray(settingsPayload?.data)) codexResetSettings = settingsPayload.data;
    }
    codexResetSettingsTarget = settingsTarget;
    codexResetSettingsToken = token;
    const overageResponse = await fetch(apiUrl("/admin/providers/codex/overage-usage"), {
      cache: "no-store",
      headers: { Authorization: `Bearer ${token}` },
    });
    const overagePayload = await overageResponse.json().catch(() => null);
    if (loadId !== providersLoadId || token !== getAdminToken() || settingsTarget !== apiUrl("/admin/providers")) {
      return;
    }
    if (overageRevision === codexOverageSettingsRevision && codexOverageSaving.size === 0) {
      if (overageResponse.ok && Array.isArray(overagePayload?.data)) codexOverageSettings = overagePayload.data;
    }
    codexOverageSettingsTarget = settingsTarget;
    codexOverageSettingsToken = token;
    codexProviderSettingsLoadedAt = Date.now();
    latestProviderHealth = payload;
    if (latestProviderCapacityChartState?.sources) {
      renderProviderCapacityList(
        latestProviderCapacityChartState.sources,
        latestProviderCapacityChartState.claude,
        latestProviderCapacityChartState.claudeAccounts
      );
    }
    providersLoadedAt = Date.now();
  } catch {
    if (loadId !== providersLoadId) return;
    if (providersLoadedAt) {
      if (latestProviderCapacityChartState?.sources) {
        renderProviderCapacityList(
          latestProviderCapacityChartState.sources,
          latestProviderCapacityChartState.claude,
          latestProviderCapacityChartState.claudeAccounts
        );
      }
      return;
    }
    latestProviderHealth = null;
    if (latestProviderCapacityChartState?.sources) {
      renderProviderCapacityList(
        latestProviderCapacityChartState.sources,
        latestProviderCapacityChartState.claude,
        latestProviderCapacityChartState.claudeAccounts
      );
    }
  } finally {
    if (loadId === providersLoadId) providersLoading = false;
  }
};

const formatPemPreview = (value) => {
  if (typeof value !== "string") return "";
  const trimmed = value.trim();
  if (!trimmed) return "";
  const flattened = trimmed.replace(/\s+/g, "");
  if (flattened.length <= 20) return flattened;
  return `${flattened.slice(0, 10)}...${flattened.slice(-6)}`;
};

const formatLimitValue = (value) => {
  if (value === -1) return "unlimited";
  if (typeof value !== "number" || !Number.isFinite(value)) return "unknown";
  return formatNumber(value);
};

const formatWindowMs = (value) => {
  if (typeof value !== "number" || !Number.isFinite(value)) return "unknown";
  const ms = Math.trunc(value);
  const presets = {
    60000: "1m",
    3600000: "1h",
    86400000: "1d",
    604800000: "1w",
  };
  const label = presets[ms];
  if (label) return `${label} (${formatNumber(ms)} ms)`;
  return `${formatNumber(ms)} ms`;
};

const formatWindowShort = (value) => {
  if (typeof value !== "number" || !Number.isFinite(value)) return "unknown";
  const ms = Math.trunc(value);
  const presets = {
    60000: "1m",
    3600000: "1h",
    86400000: "1d",
    604800000: "1w",
  };
  return presets[ms] ?? `${formatNumber(ms)} ms`;
};

const formatPlural = (count, singular, plural = `${singular}s`) =>
  `${formatNumber(count)} ${count === 1 ? singular : plural}`;

const formatAuthMethodLabel = (method) => {
  if (!method) return "unknown";
  const lookup = {
    deno_deploy_token: "Deno Deploy token",
    admin_allowlist: "Admin allowlist",
    auth_tokens_allowlist: "Allowlist token",
    kv_api_key: "API key",
    github_token: "GitHub token",
    passport_session: "Passport",
    passport_bearer: "Passport token",
    passkey_session: "Passkey",
    disabled: "Auth disabled",
  };
  return lookup[method] ?? method.replace(/_/g, " ");
};

const pad2 = (value) => String(value).padStart(2, "0");

const toDateTimeLocalValue = (ms) => {
  if (typeof ms !== "number" || !Number.isFinite(ms) || ms <= 0) return "";
  const date = new Date(ms);
  return `${date.getFullYear()}-${pad2(date.getMonth() + 1)}-${pad2(date.getDate())}T${pad2(date.getHours())}:${pad2(
    date.getMinutes()
  )}`;
};

const parseDateTimeLocalValue = (value) => {
  if (typeof value !== "string") return null;
  const trimmed = value.trim();
  if (!trimmed) return null;
  const date = new Date(trimmed);
  const ms = date.getTime();
  if (!Number.isFinite(ms)) return null;
  return Math.trunc(ms);
};

const ICON_PATHS = {
  edit: `
    <path d="M3 17.25V21h3.75L18.37 9.38l-3.75-3.75L3 17.25z"></path>
    <path d="M14.62 5.63l3.75 3.75"></path>
  `,
  close: `
    <line x1="6" y1="6" x2="18" y2="18"></line>
    <line x1="6" y1="18" x2="18" y2="6"></line>
  `,
  trash: `
    <path d="M4 7h16"></path>
    <path d="M9 7V5h6v2"></path>
    <rect x="7" y="7" width="10" height="12" rx="1"></rect>
  `,
  revoke: `
    <circle cx="12" cy="12" r="8"></circle>
    <line x1="8" y1="16" x2="16" y2="8"></line>
  `,
  restore: `
    <path d="M9 14l-4-4 4-4"></path>
    <path d="M5 10h7a6 6 0 1 1 0 12h-1"></path>
  `,
  save: `
    <path d="M19 21H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h11l5 5v11a2 2 0 0 1-2 2z"></path>
    <polyline points="17 21 17 13 7 13 7 21"></polyline>
    <polyline points="7 3 7 8 15 8"></polyline>
  `,
  plus: `
    <line x1="12" y1="5" x2="12" y2="19"></line>
    <line x1="5" y1="12" x2="19" y2="12"></line>
  `,
};

const buildIconSvg = (name) => {
  const svg = document.createElementNS("http://www.w3.org/2000/svg", "svg");
  svg.setAttribute("viewBox", "0 0 24 24");
  svg.setAttribute("aria-hidden", "true");
  svg.setAttribute("focusable", "false");
  svg.innerHTML = ICON_PATHS[name] ?? "";
  return svg;
};

const applyIconButton = (button, name, label) => {
  button.dataset.iconButton = "true";
  button.title = label;
  button.setAttribute("aria-label", label);
  button.textContent = "";
  button.appendChild(buildIconSvg(name));
};

const applyActionButton = (button, name, label) => {
  delete button.dataset.iconButton;
  button.removeAttribute("title");
  button.setAttribute("aria-label", label);
  button.textContent = "";
  const text = document.createElement("span");
  text.textContent = label;
  button.append(buildIconSvg(name), text);
};

const KERNEL_ACTIVITY_WINDOW_MS = 30 * 24 * 60 * 60 * 1000;
const KERNEL_NEAR_LIMIT_RATIO = 0.8;
const DEFAULT_API_KEY_WINDOW_MS = 604800000;
const DEFAULT_KERNEL_POLICY_LIMIT = -1;
const DEFAULT_KERNEL_POLICY_WINDOW_MS = 7 * 24 * 60 * 60 * 1000;

applyActionButton(kernelNewSaveBtn, "save", "Save rate limit");
applyActionButton(kernelPubKeyCreateBtn, "plus", "Add attestation key");

const setKernelListMessage = (text) => {
  kernelList.textContent = "";
  const message = document.createElement("p");
  message.dataset.empty = "kernel";
  message.textContent = text;
  kernelList.appendChild(message);
};

const setKernelQueueMessage = (text) => {
  kernelQueueList.textContent = "";
  const message = document.createElement("p");
  message.dataset.empty = "kernel-queue";
  message.textContent = text;
  kernelQueueList.appendChild(message);
};

const setAccessValue = (el, value, fallback = "—") => {
  if (!el) return;
  el.textContent = value && String(value).trim() ? String(value) : fallback;
};

const updateAccessApiKeysSummary = () => {
  if (!hasAdminCredential()) {
    setAccessValue(accessApiKeys, "Missing token");
    return;
  }
  if (!keysLoadedAt) {
    setAccessValue(accessApiKeys, "Not loaded");
    return;
  }
  const total = Array.isArray(allKeys) ? allKeys.length : 0;
  if (total === 0) {
    setAccessValue(accessApiKeys, "None");
    return;
  }
  const active = allKeys.filter((key) => getApiKeyStatus(key) === "active").length;
  setAccessValue(accessApiKeys, `${formatNumber(active)} active · ${formatPlural(total, "key")}`);
};

const updateAccessGithubSummary = () => {
  if (!hasAdminCredential()) {
    setAccessValue(accessGithubRepos, "Missing token");
    setAccessValue(accessGithubQueue, "Missing token");
    return;
  }
  if (kernelListLoadId === 0) {
    setAccessValue(accessGithubRepos, "Not loaded");
  } else {
    const repoRecords = Array.isArray(kernelListRecords?.repo) ? kernelListRecords.repo : [];
    if (!repoRecords.length) {
      setAccessValue(accessGithubRepos, "No analytics yet");
    } else {
      const active = repoRecords.filter((record) => getKernelTotalRequests(record) > 0).length;
      setAccessValue(accessGithubRepos, `${formatNumber(active)} active · ${formatPlural(repoRecords.length, "repo")}`);
    }
  }
  if (!kernelQueueLoadedAt) {
    setAccessValue(accessGithubQueue, "Not loaded");
  } else if (kernelQueueItems.length === 0) {
    setAccessValue(accessGithubQueue, "None");
  } else {
    setAccessValue(accessGithubQueue, formatPlural(kernelQueueItems.length, "request"));
  }
};

const updateAccessPubkeysSummary = () => {
  if (!hasAdminCredential()) {
    setAccessValue(accessKernelPubkeys, "Missing token");
    return;
  }
  if (!kernelPubKeysLoadedAt) {
    setAccessValue(accessKernelPubkeys, "Not loaded");
    return;
  }
  if (kernelPubKeys.length === 0) {
    setAccessValue(accessKernelPubkeys, "None");
    return;
  }
  setAccessValue(accessKernelPubkeys, formatPlural(kernelPubKeys.length, "key"));
};

const refreshAccessOverview = async () => {
  updateAccessApiKeysSummary();
  updateAccessGithubSummary();
  updateAccessPubkeysSummary();
  await Promise.all([
    loadSubscriptions(),
    keysLoadedAt ? Promise.resolve() : refreshKeys(),
    kernelPubKeysLoadedAt ? Promise.resolve() : refreshKernelPubKeys(),
  ]);
  updateAccessApiKeysSummary();
  updateAccessGithubSummary();
  updateAccessPubkeysSummary();
};

const getKernelListMissingTokenMessage = () => "Sign in with Passport to load GitHub access analytics and rate limits.";

const getKernelListTargetChangedMessage = () => "Target changed. Loading GitHub access analytics and rate limits...";

const getKernelQueueMissingTokenMessage = () => "Sign in with Passport to load the rate limit queue.";

const getKernelQueueTargetChangedMessage = () => "Target changed. Loading the rate limit queue...";

const normalizeKernelFilterText = (value) => value.trim().toLowerCase();

const getKernelRecordOwner = (record) => (typeof record?.owner === "string" ? record.owner : "");
const getKernelRecordRepo = (record) => (typeof record?.repo === "string" ? record.repo : "");

const getKernelRecordLabel = (record) => {
  const owner = getKernelRecordOwner(record);
  const repo = getKernelRecordRepo(record);
  if (!owner) return repo ? `unknown/${repo}` : "unknown";
  return repo ? `${owner}/${repo}` : owner;
};

const getKernelRecordUsage = (record) => {
  if (!record || typeof record !== "object") return null;
  if (Object.prototype.hasOwnProperty.call(record, "usage")) return record.usage;
  if (Object.prototype.hasOwnProperty.call(record, "total_requests")) return record;
  return null;
};

const getKernelUsageLastSeen = (usage) => {
  if (!usage || typeof usage !== "object") return null;
  if (typeof usage.last_seen_at_ms !== "number" || !Number.isFinite(usage.last_seen_at_ms)) return null;
  return Math.trunc(usage.last_seen_at_ms);
};

const getKernelWindowRequests = (record) => {
  if (typeof record?.usage_requests === "number" && Number.isFinite(record.usage_requests)) {
    return Math.trunc(record.usage_requests);
  }
  return 0;
};

const getKernelTotalRequests = (record) => {
  const usage = getKernelRecordUsage(record);
  if (!usage || typeof usage !== "object") return 0;
  return toNumber(usage.total_requests);
};

const isKernelUsageEmpty = (usage) => {
  if (usage === null || usage === undefined) return true;
  if (typeof usage !== "object") return false;
  return toNumber(usage.total_requests) <= 0;
};

const getKernelPolicyLimitValue = (record) => {
  if (!record || typeof record !== "object") return null;
  const limit = record.usage_limit_requests;
  if (typeof limit !== "number" || !Number.isFinite(limit)) return null;
  return Math.trunc(limit);
};

const openKernelPolicyEditor = (owner, repo) => {
  if (!owner || owner === "unknown") return;
  setKernelNewPanelOpen(true);
  kernelNewOwnerInput.value = owner;
  kernelNewRepoInput.value = repo ?? "";
  setKernelNewBadge("unknown", "Editing...");
  kernelNewLimitInput.focus();
  kernelNewPanel.scrollIntoView({ behavior: "smooth", block: "start" });
};

const hasKernelPolicyCap = (owner, repo, policyState) => {
  if (!policyState) return false;
  const orgAvailable = policyState.orgAvailable === true;
  const repoAvailable = policyState.repoAvailable === true;
  const orgRecord = orgAvailable && owner ? (policyState.orgLimits.get(owner) ?? null) : null;
  const repoRecord = repoAvailable && owner && repo ? (policyState.repoLimits.get(`${owner}/${repo}`) ?? null) : null;
  const orgLimit = orgAvailable ? getKernelPolicyLimitValue(orgRecord) : null;
  const repoLimit = repoAvailable ? getKernelPolicyLimitValue(repoRecord) : null;
  return (orgLimit !== null && orgLimit !== -1) || (repoLimit !== null && repoLimit !== -1);
};

const buildKernelAnalyticsSummaryRow = (usage) => {
  const infoRow = document.createElement("div");
  infoRow.dataset.keyInfo = "info";

  const hasUsage = usage && typeof usage === "object";
  const errorCount = hasUsage ? toNumber(usage.error_requests) : 0;
  appendKeyInfo(infoRow, "Requests", hasUsage ? formatNumber(usage.total_requests) : "—");
  appendKeyInfo(infoRow, "Tokens", hasUsage ? formatNumber(usage.total_tokens) : "—");
  appendKeyInfo(infoRow, "Errors", hasUsage ? formatNumber(errorCount) : "—", { state: errorCount > 0 ? "bad" : "" });
  appendKeyInfo(infoRow, "Last seen", hasUsage ? formatDate(usage.last_seen_at_ms) : "—");
  return infoRow;
};

const buildKernelOrgSummaryRow = (group) => {
  const infoRow = document.createElement("div");
  infoRow.dataset.keyInfo = "info";

  const repos = Array.isArray(group?.repos) ? group.repos : [];
  const repoTotal = repos.length;
  let activeRepos = 0;
  let lastSeen = 0;

  repos.forEach((record) => {
    const usage = getKernelRecordUsage(record);
    if (usage && typeof usage === "object") {
      if (toNumber(usage.total_requests) > 0) activeRepos += 1;
      const seen = getKernelUsageLastSeen(usage);
      if (seen !== null) lastSeen = Math.max(lastSeen, seen);
    }
  });

  if (repoTotal === 0) {
    const orgUsage = group?.org ? getKernelRecordUsage(group.org) : null;
    const orgSeen = getKernelUsageLastSeen(orgUsage);
    if (orgSeen !== null) lastSeen = orgSeen;
  }

  appendKeyInfo(infoRow, "Repos", formatNumber(repoTotal));
  appendKeyInfo(infoRow, "Active repos", formatNumber(activeRepos));
  appendKeyInfo(infoRow, "Last seen", lastSeen ? formatDate(lastSeen) : "—");
  return infoRow;
};

const summarizeKernelPolicyCoverage = (records, policyState) => {
  let total = 0;
  let unbounded = 0;

  records.forEach((record) => {
    if (getKernelTotalRequests(record) <= 0) return;
    total += 1;
    if (policyState?.available) {
      const owner = getKernelRecordOwner(record);
      const repo = getKernelRecordRepo(record);
      if (!hasKernelPolicyCap(owner, repo, policyState)) unbounded += 1;
    }
  });

  return { total, unbounded };
};

const updateKernelAttention = (summary, policyState) => {
  const hasUsage = summary?.total > 0;
  if (!policyState?.available) {
    if (!hasUsage) {
      setKernelAttention("");
      return;
    }
    const message = policyState?.message
      ? `Rate limit data unavailable: ${policyState.message}`
      : "Rate limit data unavailable.";
    setKernelAttention(message);
    return;
  }
  if (!summary || summary.total === 0 || summary.unbounded === 0) {
    setKernelAttention("");
    return;
  }
  const label = "repos";
  const countText = `${summary.unbounded} of ${summary.total}`;
  setKernelAttention(`Attention: ${countText} ${label} with analytics have no caps (rate limits unset or unlimited).`);
};

const normalizeKernelListRecords = (records) => ({
  org: Array.isArray(records?.org) ? records.org : [],
  repo: Array.isArray(records?.repo) ? records.repo : [],
});

const recordMatchesKernelFilters = (record, filterText, filterMode, nowMs) => {
  const label = getKernelRecordLabel(record).toLowerCase();
  if (filterText && !label.includes(filterText)) return false;

  const usage = getKernelRecordUsage(record);
  if (filterMode === "active") {
    const lastSeen = getKernelUsageLastSeen(usage);
    return lastSeen !== null && lastSeen >= nowMs - KERNEL_ACTIVITY_WINDOW_MS;
  }
  if (filterMode === "near-limit") {
    const limit = getKernelPolicyLimitValue(record);
    if (limit === null || limit <= 0 || limit === -1) return false;
    const current = getKernelWindowRequests(record);
    return current / limit >= KERNEL_NEAR_LIMIT_RATIO;
  }
  if (filterMode === "no-usage") {
    return isKernelUsageEmpty(usage);
  }
  return true;
};

const applyKernelFilters = (records) => {
  const { org, repo } = normalizeKernelListRecords(records);
  const filterText = normalizeKernelFilterText(kernelFilterInput.value);
  const filterMode = kernelShowSelect.value;
  const nowMs = Date.now();

  return {
    org: org.filter((record) => recordMatchesKernelFilters(record, filterText, filterMode, nowMs)),
    repo: repo.filter((record) => recordMatchesKernelFilters(record, filterText, filterMode, nowMs)),
  };
};

const getKernelRecordLastSeen = (record) => getKernelUsageLastSeen(getKernelRecordUsage(record)) ?? 0;

const buildKernelGroups = (records) => {
  const { org, repo } = normalizeKernelListRecords(records);
  const groups = new Map();
  const ensureGroup = (owner) => {
    const key = owner || "unknown";
    const existing = groups.get(key);
    if (existing) return existing;
    const next = { owner: key, org: null, repos: [] };
    groups.set(key, next);
    return next;
  };

  org.forEach((record) => {
    const owner = getKernelRecordOwner(record);
    const group = ensureGroup(owner);
    group.org = record;
  });

  repo.forEach((record) => {
    const owner = getKernelRecordOwner(record);
    const group = ensureGroup(owner);
    group.repos.push(record);
  });

  return [...groups.values()];
};

const getKernelGroupMetrics = (group) => {
  let lastSeen = 0;
  let usage = 0;
  const records = [];
  if (group.org) records.push(group.org);
  if (Array.isArray(group.repos)) records.push(...group.repos);
  records.forEach((record) => {
    lastSeen = Math.max(lastSeen, getKernelRecordLastSeen(record));
    usage = Math.max(usage, getKernelTotalRequests(record));
  });
  return { lastSeen, usage };
};

const sortKernelGroups = (groups) => {
  const mode = kernelSortSelect.value;
  const sorted = [...groups];
  sorted.sort((a, b) => {
    const aMetrics = getKernelGroupMetrics(a);
    const bMetrics = getKernelGroupMetrics(b);
    if (mode === "recent") {
      const aSeen = aMetrics.lastSeen;
      const bSeen = bMetrics.lastSeen;
      if (aSeen !== bSeen) return bSeen - aSeen;
    } else if (mode === "usage") {
      const aUsage = aMetrics.usage;
      const bUsage = bMetrics.usage;
      if (aUsage !== bUsage) return bUsage - aUsage;
    }
    return a.owner.localeCompare(b.owner);
  });
  return sorted;
};

const sortKernelRepoRecords = (records) => {
  const mode = kernelSortSelect.value;
  const sorted = [...records];
  sorted.sort((a, b) => {
    if (mode === "recent") {
      const aSeen = getKernelRecordLastSeen(a);
      const bSeen = getKernelRecordLastSeen(b);
      if (aSeen !== bSeen) return bSeen - aSeen;
    } else if (mode === "usage") {
      const aUsage = getKernelTotalRequests(a);
      const bUsage = getKernelTotalRequests(b);
      if (aUsage !== bUsage) return bUsage - aUsage;
    }
    return getKernelRecordRepo(a).localeCompare(getKernelRecordRepo(b));
  });
  return sorted;
};

const formatKernelListBadge = (counts) => {
  const orgTotal = counts?.orgTotal ?? 0;
  const repoTotal = counts?.repoTotal ?? 0;
  const orgVisible = counts?.orgVisible ?? 0;
  const repoVisible = counts?.repoVisible ?? 0;
  const total = orgTotal + repoTotal;
  if (total === 0) return "No analytics or rate limits";

  const buildCountText = (visible, totalCount, singular, plural) => {
    if (totalCount === 0) return "";
    if (visible === totalCount) return `${totalCount} ${totalCount === 1 ? singular : plural}`;
    return `${visible}/${totalCount} ${plural}`;
  };

  const orgText = buildCountText(orgVisible, orgTotal, "org", "orgs");
  const repoText = buildCountText(repoVisible, repoTotal, "repo", "repos");
  return [orgText, repoText].filter(Boolean).join(" · ");
};

const refreshKernelList = () => {
  if (!kernelListRecords || typeof kernelListRecords !== "object") {
    setKernelListMessage("No analytics or rate limits yet.");
    setKernelListBadge("ok", formatKernelListBadge({ orgTotal: 0, repoTotal: 0, orgVisible: 0, repoVisible: 0 }));
    return;
  }
  const result = renderKernelList(kernelListRecords, kernelPolicyState);
  setKernelListBadge("ok", formatKernelListBadge(result));
};

const refreshKernelListDebounced = debounce(refreshKernelList, 250);

const setKernelPubKeysMessage = (text) => {
  kernelPubKeysList.textContent = "";
  const message = document.createElement("p");
  message.dataset.empty = "kernel-pubkeys";
  message.textContent = text;
  kernelPubKeysList.appendChild(message);
};

const renderKernelPolicyQueue = (records) => {
  kernelQueueList.textContent = "";
  if (!Array.isArray(records) || records.length === 0) {
    setKernelQueueMessage("No rate limit gaps yet.");
    return;
  }

  let rendered = 0;
  records.forEach((record, index) => {
    if (!record || typeof record !== "object") return;
    const owner = typeof record.owner === "string" ? record.owner : "";
    const repo = typeof record.repo === "string" ? record.repo : "";
    if (!owner || !repo) return;
    const lastRoute = typeof record.last_route === "string" ? record.last_route : "";

    const row = document.createElement("div");
    row.dataset.key = "kernel-queue";
    row.dataset.state = "warning";
    row.style.setProperty("--i", index);
    row.setAttribute("role", "listitem");

    const main = document.createElement("div");
    main.dataset.keyMain = "main";

    const header = document.createElement("div");
    header.dataset.keyHeader = "header";

    const title = document.createElement("div");
    title.dataset.keyTitle = "title";
    title.textContent = `${owner}/${repo}`;

    const controls = document.createElement("div");
    controls.dataset.keyControls = "controls";

    const status = document.createElement("span");
    status.dataset.badge = "status";
    status.dataset.state = "bad";
    status.textContent = "Needs rate limit";

    const actionRow = document.createElement("div");
    actionRow.dataset.actionRow = "actions";
    const addBtn = document.createElement("button");
    addBtn.type = "button";
    addBtn.dataset.variant = "primary";
    applyIconButton(addBtn, "plus", `Add rate limit for ${owner}/${repo}`);
    actionRow.appendChild(addBtn);

    controls.appendChild(status);
    controls.appendChild(actionRow);
    header.appendChild(title);
    header.appendChild(controls);

    const infoRow = document.createElement("div");
    infoRow.dataset.keyInfo = "info";
    appendKeyInfo(infoRow, "Requests", formatNumber(record.request_count));
    appendKeyInfo(infoRow, "First seen", formatDate(record.first_seen_at_ms));
    appendKeyInfo(infoRow, "Last seen", formatDate(record.last_seen_at_ms));
    appendKeyInfo(infoRow, "Route", lastRoute ? lastRoute : "unknown", { mono: true });

    main.appendChild(header);
    main.appendChild(infoRow);
    row.appendChild(main);
    kernelQueueList.appendChild(row);
    rendered += 1;

    addBtn.addEventListener("click", (event) => {
      event.stopPropagation();
      openKernelPolicyEditor(owner, repo);
    });
  });

  if (rendered === 0) {
    setKernelQueueMessage("No rate limit gaps yet.");
  }

  updateAccessGithubSummary();
};

const refreshKernelPolicyQueue = async () => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKernelQueueBadge("bad", "Missing token");
    setKernelQueueMessage(getKernelQueueMissingTokenMessage());
    updateAccessGithubSummary();
    return;
  }

  if (kernelQueueLoading) return;
  kernelQueueLoading = true;
  setKernelQueueBadge("unknown", kernelQueueLoadedAt ? "Cached · refreshing" : "Loading...");

  try {
    const res = await fetch(apiUrl("/admin/kernel-policy-queue"), {
      headers: { Authorization: `Bearer ${token}` },
      cache: "no-store",
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      if (kernelQueueLoadedAt) {
        setKernelQueueBadge("unknown", "Cached · refresh unavailable");
        return;
      }
      setKernelQueueBadge("bad", data?.error?.message ?? "Error");
      setKernelQueueMessage("Failed to load the rate limit queue.");
      return;
    }

    const records = Array.isArray(data?.data) ? data.data : [];
    kernelQueueItems = records;
    kernelQueueLoadedAt = Date.now();
    renderKernelPolicyQueue(records);
    setKernelQueueBadge(
      "ok",
      records.length === 0 ? "No requests" : `${records.length} request${records.length === 1 ? "" : "s"}`
    );
  } catch {
    if (kernelQueueLoadedAt) {
      setKernelQueueBadge("unknown", "Cached · offline");
      return;
    }
    kernelQueueItems = [];
    setKernelQueueBadge("bad", "Offline");
    setKernelQueueMessage("Failed to load the rate limit queue.");
  } finally {
    kernelQueueLoading = false;
    updateAccessGithubSummary();
  }
};

const ensureKernelPolicyQueueLoaded = async () => {
  if (currentAdminView !== "kernel") return;
  if (kernelQueueLoading) return;
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKernelQueueBadge("bad", "Missing token");
    setKernelQueueMessage(getKernelQueueMissingTokenMessage());
    updateAccessGithubSummary();
    return;
  }
  if (kernelQueueLoadedAt && Date.now() - kernelQueueLoadedAt < 10_000) {
    const count = kernelQueueItems.length;
    setKernelQueueBadge("ok", count === 0 ? "No requests" : `${count} request${count === 1 ? "" : "s"}`);
    updateAccessGithubSummary();
    return;
  }
  await refreshKernelPolicyQueue();
};

const setKernelNewPanelOpen = (open) => {
  kernelNewPanel.hidden = !open;
  applyActionButton(kernelNewToggle, open ? "close" : "plus", open ? "Close form" : "New rate limit");
  if (!open) {
    resetKernelNewForm();
  }
};

const resetKernelNewForm = () => {
  kernelNewOwnerInput.value = "";
  kernelNewRepoInput.value = "";
  kernelNewLimitInput.value = "-1";
  kernelNewWindowInput.value = "";
  kernelNewExpiresInput.value = "";
  kernelNewNeverInput.checked = true;
  kernelNewExpiresInput.disabled = true;
  setKernelNewBadge("unknown", "Idle");
};

const resetKernelPubKeyForm = () => {
  kernelPubKeyAppIdInput.value = "";
  kernelPubKeyOwnerInput.value = "";
  kernelPubKeyPemInput.value = "";
  setKernelPubKeyCreateBadge("unknown", "Idle");
};

const setKernelNewWindowPreset = (ms) => {
  kernelNewWindowInput.value = String(ms);
};

const parseKernelLimitValue = (raw, setBadgeFn) => {
  const trimmed = raw.trim();
  if (!trimmed) {
    setBadgeFn("bad", "Rate limit required");
    return null;
  }
  if (trimmed === "unlimited" || trimmed === "-1") return -1;
  const parsed = Number(trimmed);
  if (!Number.isFinite(parsed) || parsed < 0) {
    setBadgeFn("bad", "Invalid rate limit");
    return null;
  }
  return Math.trunc(parsed);
};

const parseKernelWindowValue = (raw, setBadgeFn) => {
  const trimmed = raw.trim();
  if (!trimmed) return { ok: true, value: null };
  const parsed = Number(trimmed);
  if (!Number.isFinite(parsed) || parsed <= 0) {
    setBadgeFn("bad", "Invalid window");
    return { ok: false, value: null };
  }
  return { ok: true, value: Math.trunc(parsed) };
};

const parseKernelExpiresValue = (raw, never, setBadgeFn) => {
  if (never) return { ok: true, value: -1 };
  const parsed = parseDateTimeLocalValue(raw);
  if (parsed === null) {
    setBadgeFn("bad", "Expiration required");
    return { ok: false, value: null };
  }
  if (parsed <= Date.now()) {
    setBadgeFn("bad", "Expiration must be in the future");
    return { ok: false, value: null };
  }
  return { ok: true, value: parsed };
};

const saveNewKernelLimit = async () => {
  if (kernelNewSaving) return;
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKernelNewBadge("bad", "Missing token");
    setAuthBadge("bad", "Missing token");
    tokenInput.focus();
    return;
  }

  const owner = kernelNewOwnerInput.value.trim();
  if (!owner) {
    setKernelNewBadge("bad", "Owner required");
    kernelNewOwnerInput.focus();
    return;
  }

  const repo = kernelNewRepoInput.value.trim();
  const scope = repo ? "repo" : "org";

  const limitValue = parseKernelLimitValue(kernelNewLimitInput.value, setKernelNewBadge);
  if (limitValue === null) return;
  const windowResult = parseKernelWindowValue(kernelNewWindowInput.value, setKernelNewBadge);
  if (!windowResult.ok) return;
  const expiresResult = parseKernelExpiresValue(
    kernelNewExpiresInput.value,
    kernelNewNeverInput.checked,
    setKernelNewBadge
  );
  if (!expiresResult.ok) return;

  kernelNewSaving = true;
  kernelNewSaveBtn.disabled = true;
  setKernelNewBadge("unknown", "Saving...");

  try {
    const payload = {
      owner,
      scope,
      usage_limit_requests: limitValue,
      expires_at_ms: expiresResult.value,
    };
    if (scope === "repo") payload.repo = repo;
    if (windowResult.value !== null) payload.window_ms = windowResult.value;

    const res = await fetch(apiUrl("/admin/kernel-usage"), {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        Authorization: `Bearer ${token}`,
      },
      body: JSON.stringify(payload),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      setKernelNewBadge("bad", data?.error?.message ?? "Error");
      return;
    }

    setKernelNewBadge("ok", "Saved");
    setKernelNewPanelOpen(false);
    await loadKernelList();
    kernelQueueLoadedAt = 0;
    await ensureKernelPolicyQueueLoaded();
  } catch {
    setKernelNewBadge("bad", "Offline");
  } finally {
    kernelNewSaving = false;
    kernelNewSaveBtn.disabled = false;
  }
};

const fetchKernelPolicyList = async (token, scope) => {
  try {
    const url = new URL(apiUrl("/admin/kernel-usage"));
    url.searchParams.set("scope", scope);
    url.searchParams.set("list", "1");

    const res = await fetch(url.toString(), {
      headers: { Authorization: `Bearer ${token}` },
      cache: "no-store",
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      return { ok: false, message: data?.error?.message ?? "Error", records: [] };
    }
    return { ok: true, message: "", records: Array.isArray(data?.limits) ? data.limits : [] };
  } catch {
    return { ok: false, message: "Offline", records: [] };
  }
};

const fetchKernelUsageInventory = async (token, scope) => {
  try {
    const url = new URL(apiUrl("/admin/kernel-usage"));
    url.searchParams.set("scope", scope);
    url.searchParams.set("list", "1");
    url.searchParams.set("inventory", "1");

    const res = await fetch(url.toString(), {
      headers: { Authorization: `Bearer ${token}` },
      cache: "no-store",
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      return { ok: false, message: data?.error?.message ?? "Error", records: [] };
    }
    return { ok: true, message: "", records: Array.isArray(data?.usage) ? data.usage : [] };
  } catch {
    return { ok: false, message: "Offline", records: [] };
  }
};

const buildKernelPolicyStateFromLists = (orgResult, repoResult) => {
  if (!orgResult.ok && !repoResult.ok) {
    const message = [orgResult.message, repoResult.message].filter(Boolean).join(" · ") || "Unavailable";
    return {
      available: false,
      message,
      orgAvailable: false,
      repoAvailable: false,
      orgLimits: new Map(),
      repoLimits: new Map(),
    };
  }

  const orgLimits = new Map();
  if (orgResult.ok) {
    orgResult.records.forEach((record) => {
      const owner = typeof record?.owner === "string" ? record.owner : "";
      if (owner) orgLimits.set(owner, record);
    });
  }

  const repoLimits = new Map();
  if (repoResult.ok) {
    repoResult.records.forEach((record) => {
      const owner = typeof record?.owner === "string" ? record.owner : "";
      const repo = typeof record?.repo === "string" ? record.repo : "";
      if (owner && repo) repoLimits.set(`${owner}/${repo}`, record);
    });
  }

  const messageParts = [];
  if (!orgResult.ok) messageParts.push(`Org rate limits unavailable: ${orgResult.message}`);
  if (!repoResult.ok) messageParts.push(`Repo rate limits unavailable: ${repoResult.message}`);

  return {
    available: orgResult.ok && repoResult.ok,
    message: messageParts.join(" · "),
    orgAvailable: orgResult.ok,
    repoAvailable: repoResult.ok,
    orgLimits,
    repoLimits,
  };
};

const mergeKernelRecords = (usageRecords, policyRecords, scope) => {
  const usageMap = new Map();
  usageRecords.forEach((record) => {
    if (!record || typeof record !== "object") return;
    const owner = getKernelRecordOwner(record);
    const repo = scope === "repo" ? getKernelRecordRepo(record) : "";
    if (!owner || (scope === "repo" && !repo)) return;
    const key = scope === "repo" ? `${owner}/${repo}` : owner;
    usageMap.set(key, record);
  });

  const policyMap = new Map();
  policyRecords.forEach((record) => {
    if (!record || typeof record !== "object") return;
    const owner = getKernelRecordOwner(record);
    const repo = scope === "repo" ? getKernelRecordRepo(record) : "";
    if (!owner || (scope === "repo" && !repo)) return;
    const key = scope === "repo" ? `${owner}/${repo}` : owner;
    policyMap.set(key, record);
  });

  const keys = new Set([...usageMap.keys(), ...policyMap.keys()]);
  const merged = [];
  keys.forEach((key) => {
    const usage = usageMap.get(key) ?? null;
    const policy = policyMap.get(key) ?? null;
    const owner = policy?.owner ?? usage?.owner ?? (scope === "repo" ? key.split("/")[0] : key);
    const repo = scope === "repo" ? (policy?.repo ?? usage?.repo ?? key.split("/")[1]) : "";
    const record = policy ? policy : { owner, repo };
    record.owner = owner;
    record.repo = scope === "repo" ? repo : "";
    record.usage = usage ?? null;
    merged.push(record);
  });

  return merged;
};

const loadKernelList = async () => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKernelListBadge("bad", "Missing token");
    setAuthBadge("bad", "Missing token");
    setKernelListMessage(getKernelListMissingTokenMessage());
    resetKernelPolicyState();
    setKernelAttention("");
    updateAccessGithubSummary();
    return;
  }

  const loadId = ++kernelListLoadId;
  if (kernelListLoadedAt) {
    setKernelListBadge("unknown", "Cached · refreshing");
  } else {
    setKernelListBadge("unknown", "Loading...");
    resetKernelPolicyState();
    setKernelAttention("");
  }

  try {
    const [orgUsageResult, repoUsageResult, orgPolicyResult, repoPolicyResult] = await Promise.all([
      fetchKernelUsageInventory(token, "org"),
      fetchKernelUsageInventory(token, "repo"),
      fetchKernelPolicyList(token, "org"),
      fetchKernelPolicyList(token, "repo"),
    ]);
    if (loadId !== kernelListLoadId) return;
    if (!orgUsageResult.ok && !repoUsageResult.ok && !orgPolicyResult.ok && !repoPolicyResult.ok) {
      const message =
        [orgUsageResult.message, repoUsageResult.message, orgPolicyResult.message, repoPolicyResult.message]
          .filter(Boolean)
          .join(" · ") || "Error";
      if (kernelListLoadedAt) {
        setKernelListBadge("unknown", "Cached · refresh unavailable");
        updateAccessGithubSummary();
        return;
      }
      setKernelListBadge("bad", message);
      setKernelListMessage(message);
      updateAccessGithubSummary();
      return;
    }

    kernelPolicyState = buildKernelPolicyStateFromLists(orgPolicyResult, repoPolicyResult);
    kernelListRecords = {
      org: mergeKernelRecords(
        orgUsageResult.ok ? orgUsageResult.records : [],
        orgPolicyResult.ok ? orgPolicyResult.records : [],
        "org"
      ),
      repo: mergeKernelRecords(
        repoUsageResult.ok ? repoUsageResult.records : [],
        repoPolicyResult.ok ? repoPolicyResult.records : [],
        "repo"
      ),
    };
    const result = renderKernelList(kernelListRecords, kernelPolicyState);
    kernelListLoadedAt = Date.now();
    const badgeText = formatKernelListBadge(result);
    const warnings = [];
    if (!orgUsageResult.ok) warnings.push(`Org analytics ${orgUsageResult.message}`);
    if (!repoUsageResult.ok) warnings.push(`Repo analytics ${repoUsageResult.message}`);
    if (!orgPolicyResult.ok) warnings.push(`Org rate limits ${orgPolicyResult.message}`);
    if (!repoPolicyResult.ok) warnings.push(`Repo rate limits ${repoPolicyResult.message}`);
    if (warnings.length) {
      setKernelListBadge("warning", `${badgeText} · ${warnings.join(" · ")}`);
    } else {
      setKernelListBadge("ok", badgeText);
    }
    updateAccessGithubSummary();
  } catch {
    if (loadId !== kernelListLoadId) return;
    if (kernelListLoadedAt) {
      setKernelListBadge("unknown", "Cached · offline");
      updateAccessGithubSummary();
      return;
    }
    setKernelListBadge("bad", "Offline");
    setKernelListMessage("Request failed.");
    updateAccessGithubSummary();
  }
};

const KERNEL_ANALYTICS_DETAILS = {
  label: "Analytics",
  unavailable: "Analytics unavailable.",
  empty: "No analytics yet.",
};

const buildKernelPolicyPlaceholder = (record, options = {}) => {
  const owner = options.owner ?? getKernelRecordOwner(record);
  const repo = options.repo ?? getKernelRecordRepo(record);
  const scope = options.scope ?? (repo ? "repo" : "org");
  const titleText = options.titleText || (repo ? repo : owner || "unknown");
  const policyAvailable = options.policyAvailable !== false;
  const showDetails = options.showDetails ?? options.isSubtile === true;
  const canAdd = policyAvailable && owner && owner !== "unknown" && (scope === "org" || repo);

  const row = document.createElement("div");
  row.dataset.key = "kernel-policy";
  row.dataset.state = "warning";
  if (options.isSubtile) row.dataset.subtile = "true";
  if (typeof options.index === "number") row.style.setProperty("--i", options.index);
  row.setAttribute("role", "listitem");

  const main = document.createElement("div");
  main.dataset.keyMain = "main";

  const header = document.createElement("div");
  header.dataset.keyHeader = "header";

  const title = document.createElement("div");
  title.dataset.keyTitle = "title";
  title.textContent = titleText;

  header.appendChild(title);
  main.appendChild(header);

  const usage = getKernelRecordUsage(record);
  const summaryRow = options.summaryRow ?? buildKernelAnalyticsSummaryRow(usage);
  if (summaryRow) main.appendChild(summaryRow);

  const infoRow = document.createElement("div");
  infoRow.dataset.keyInfo = "info";
  const policyLabel = scope === "repo" ? "Repo rate limit" : "Org rate limit";
  const policyValue = policyAvailable ? "Not set" : "Unavailable";
  const policyItem = appendKeyInfo(infoRow, policyLabel, policyValue, { state: "warning" });
  if (canAdd) {
    const addBtn = document.createElement("button");
    addBtn.type = "button";
    addBtn.dataset.variant = "primary";
    applyIconButton(addBtn, "plus", scope === "repo" ? "Add repo rate limit" : "Add org rate limit");
    const valueText = document.createElement("span");
    valueText.textContent = policyValue;
    policyItem.valueEl.textContent = "";
    policyItem.valueEl.dataset.inlineActions = "true";
    policyItem.valueEl.appendChild(valueText);
    policyItem.valueEl.appendChild(addBtn);
    addBtn.addEventListener("click", (event) => {
      event.stopPropagation();
      openKernelPolicyEditor(owner, scope === "repo" ? repo : "");
    });
  }
  appendKeyInfo(infoRow, "Window", "—");
  appendKeyInfo(infoRow, "Window requests", "—");
  appendKeyInfo(infoRow, "Reset at", "—");
  appendKeyInfo(infoRow, "Expires", "—");
  appendKeyInfo(infoRow, "Updated", "—");
  main.appendChild(infoRow);

  if (showDetails) {
    main.appendChild(buildUsageDetails(usage, KERNEL_ANALYTICS_DETAILS));
  }

  row.appendChild(main);
  return row;
};

const buildKernelPolicyTile = (record, options = {}) => {
  if (!record || typeof record !== "object") return null;
  const owner = options.owner ?? getKernelRecordOwner(record);
  const repo = options.repo ?? getKernelRecordRepo(record);
  const scope = options.scope ?? (repo ? "repo" : "org");
  const titleText = options.titleText || (repo ? repo : owner || "unknown");
  const confirmLabel = repo ? `${owner}/${repo}` : owner || titleText;

  const row = document.createElement("div");
  row.dataset.key = "kernel-policy";
  if (options.isSubtile) row.dataset.subtile = "true";
  if (typeof options.index === "number") row.style.setProperty("--i", options.index);
  const expired = isExpiredAt(record.expires_at_ms);
  row.dataset.state = expired || record.usage_limit_requests === 0 ? "revoked" : "active";
  row.setAttribute("role", "listitem");

  const main = document.createElement("div");
  main.dataset.keyMain = "main";

  const header = document.createElement("div");
  header.dataset.keyHeader = "header";

  const title = document.createElement("div");
  title.dataset.keyTitle = "title";
  title.textContent = titleText;

  const controls = document.createElement("div");
  controls.dataset.keyControls = "controls";

  const actionRow = document.createElement("div");
  actionRow.dataset.actionRow = "actions";

  const editBtn = document.createElement("button");
  editBtn.type = "button";
  applyIconButton(editBtn, "edit", "Edit rate limit");

  const deleteBtn = document.createElement("button");
  deleteBtn.type = "button";
  deleteBtn.dataset.variant = "danger";
  applyIconButton(deleteBtn, "trash", "Delete rate limit");

  actionRow.appendChild(editBtn);
  actionRow.appendChild(deleteBtn);
  controls.appendChild(actionRow);
  header.appendChild(title);
  header.appendChild(controls);

  const usage = getKernelRecordUsage(record);
  const summaryRow = options.summaryRow ?? buildKernelAnalyticsSummaryRow(usage);

  const infoRow = document.createElement("div");
  infoRow.dataset.keyInfo = "info";

  const limitState = record.usage_limit_requests === 0 ? "bad" : "";
  const limitInfo = appendKeyInfo(
    infoRow,
    "Rate limit",
    formatLimitValue(record.usage_limit_requests),
    limitState ? { state: limitState } : {}
  );
  const windowInfo = appendKeyInfo(infoRow, "Window", formatWindowMs(record.window_ms));
  const usageInfo = appendKeyInfo(infoRow, "Window requests", formatNumber(record.usage_requests));
  const resetInfo = appendKeyInfo(infoRow, "Reset at", formatDate(record.usage_reset_at_ms));
  const expiresInfo = appendKeyInfo(infoRow, "Expires", formatExpires(record.expires_at_ms), {
    state: expired ? "bad" : "",
  });
  const updatedInfo = appendKeyInfo(infoRow, "Updated", formatDate(record.updated_at_ms));

  main.appendChild(header);
  if (summaryRow) main.appendChild(summaryRow);
  main.appendChild(infoRow);

  const editPanel = document.createElement("div");
  editPanel.dataset.editPanel = "panel";
  editPanel.hidden = true;

  const editFields = document.createElement("div");
  editFields.dataset.editFields = "fields";

  const limitField = document.createElement("label");
  limitField.dataset.field = "true";
  const limitLabel = document.createElement("span");
  limitLabel.dataset.label = "label";
  limitLabel.textContent = "Rate limit";
  const limitInput = document.createElement("input");
  limitInput.type = "number";
  limitInput.inputMode = "numeric";
  limitInput.value = typeof record.usage_limit_requests === "number" ? String(record.usage_limit_requests) : "-1";
  limitField.appendChild(limitLabel);
  limitField.appendChild(limitInput);

  const windowField = document.createElement("label");
  windowField.dataset.field = "true";
  const windowLabel = document.createElement("span");
  windowLabel.dataset.label = "label";
  windowLabel.textContent = "Window (ms)";
  const windowInput = document.createElement("input");
  windowInput.type = "number";
  windowInput.inputMode = "numeric";
  windowInput.value = typeof record.window_ms === "number" ? String(Math.trunc(record.window_ms)) : "";
  windowField.appendChild(windowLabel);
  windowField.appendChild(windowInput);

  const expiresField = document.createElement("label");
  expiresField.dataset.field = "true";
  const expiresLabel = document.createElement("span");
  expiresLabel.dataset.label = "label";
  expiresLabel.textContent = "Expires";
  const expiresInput = document.createElement("input");
  expiresInput.type = "datetime-local";
  expiresInput.value = record.expires_at_ms === -1 ? "" : toDateTimeLocalValue(record.expires_at_ms);
  expiresInput.disabled = record.expires_at_ms === -1;
  expiresField.appendChild(expiresLabel);
  expiresField.appendChild(expiresInput);

  const neverLabel = document.createElement("label");
  neverLabel.dataset.check = "true";
  const neverInput = document.createElement("input");
  neverInput.type = "checkbox";
  neverInput.checked = record.expires_at_ms === -1;
  const neverText = document.createElement("span");
  neverText.textContent = "Never expires";
  neverLabel.appendChild(neverInput);
  neverLabel.appendChild(neverText);

  editFields.appendChild(limitField);
  editFields.appendChild(windowField);
  editFields.appendChild(expiresField);

  const presetRow = document.createElement("div");
  presetRow.dataset.layout = "row";
  const preset1m = document.createElement("button");
  preset1m.type = "button";
  preset1m.textContent = "1m";
  const preset1h = document.createElement("button");
  preset1h.type = "button";
  preset1h.textContent = "1h";
  const preset1d = document.createElement("button");
  preset1d.type = "button";
  preset1d.textContent = "1d";
  const preset1w = document.createElement("button");
  preset1w.type = "button";
  preset1w.textContent = "1w";
  presetRow.appendChild(preset1m);
  presetRow.appendChild(preset1h);
  presetRow.appendChild(preset1d);
  presetRow.appendChild(preset1w);

  const editActions = document.createElement("div");
  editActions.dataset.actionRow = "actions";
  const saveBtn = document.createElement("button");
  saveBtn.type = "button";
  saveBtn.dataset.variant = "primary";
  applyIconButton(saveBtn, "save", "Save changes");
  const cancelBtn = document.createElement("button");
  cancelBtn.type = "button";
  cancelBtn.textContent = "Cancel";
  editActions.appendChild(saveBtn);
  editActions.appendChild(cancelBtn);

  const editBadge = document.createElement("span");
  editBadge.dataset.badge = "status";
  editBadge.dataset.state = "unknown";
  editBadge.textContent = "Idle";

  editPanel.appendChild(editFields);
  editPanel.appendChild(neverLabel);
  editPanel.appendChild(presetRow);
  editPanel.appendChild(editActions);
  editPanel.appendChild(editBadge);

  main.appendChild(editPanel);
  const hasUsageField = Object.prototype.hasOwnProperty.call(record, "usage");
  const detailUsage = hasUsageField ? record.usage : undefined;
  if (hasUsageField && options.showDetails !== false) {
    main.appendChild(buildUsageDetails(detailUsage, KERNEL_ANALYTICS_DETAILS));
  }
  row.appendChild(main);

  const setEditBadge = (state, text) => setBadge(editBadge, state, text);

  const resetEditInputs = () => {
    limitInput.value = typeof record.usage_limit_requests === "number" ? String(record.usage_limit_requests) : "-1";
    windowInput.value = typeof record.window_ms === "number" ? String(Math.trunc(record.window_ms)) : "";
    neverInput.checked = record.expires_at_ms === -1;
    expiresInput.disabled = neverInput.checked;
    expiresInput.value = neverInput.checked ? "" : toDateTimeLocalValue(record.expires_at_ms);
    setEditBadge("unknown", "Idle");
  };

  const updateInfo = (updated) => {
    const next = updated ?? record;
    const nextExpired = isExpiredAt(next.expires_at_ms);
    limitInfo.valueEl.textContent = formatLimitValue(next.usage_limit_requests);
    if (nextExpired || next.usage_limit_requests === 0) {
      limitInfo.item.dataset.state = "bad";
      row.dataset.state = "revoked";
    } else {
      delete limitInfo.item.dataset.state;
      row.dataset.state = "active";
    }
    windowInfo.valueEl.textContent = formatWindowMs(next.window_ms);
    usageInfo.valueEl.textContent = formatNumber(next.usage_requests);
    resetInfo.valueEl.textContent = formatDate(next.usage_reset_at_ms);
    expiresInfo.valueEl.textContent = formatExpires(next.expires_at_ms);
    if (nextExpired) {
      expiresInfo.item.dataset.state = "bad";
    } else {
      delete expiresInfo.item.dataset.state;
    }
    updatedInfo.valueEl.textContent = formatDate(next.updated_at_ms);
  };

  const saveEdits = async () => {
    const limitValue = parseKernelLimitValue(limitInput.value, setEditBadge);
    if (limitValue === null) return;
    const windowResult = parseKernelWindowValue(windowInput.value, setEditBadge);
    if (!windowResult.ok) return;
    const expiresResult = parseKernelExpiresValue(expiresInput.value, neverInput.checked, setEditBadge);
    if (!expiresResult.ok) return;

    const token = getAdminToken();
    if (!token && !hasAdminCredential()) {
      setEditBadge("bad", "Missing token");
      setAuthBadge("bad", "Missing token");
      tokenInput.focus();
      return;
    }

    saveBtn.disabled = true;
    setEditBadge("unknown", "Saving...");

    try {
      const payload = {
        owner,
        scope,
        usage_limit_requests: limitValue,
        expires_at_ms: expiresResult.value,
      };
      if (scope === "repo") payload.repo = repo;
      if (windowResult.value !== null) payload.window_ms = windowResult.value;

      const res = await fetch(apiUrl("/admin/kernel-usage"), {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
          Authorization: `Bearer ${token}`,
        },
        body: JSON.stringify(payload),
      });
      const data = await res.json().catch(() => null);
      if (!res.ok) {
        setEditBadge("bad", data?.error?.message ?? "Error");
        toast.error("Save failed", { description: data?.error?.message ?? "Error" });
        return;
      }

      if (data?.limit && typeof data.limit === "object") {
        Object.assign(record, data.limit);
      } else {
        record.usage_limit_requests = limitValue;
        if (windowResult.value !== null) record.window_ms = windowResult.value;
        record.expires_at_ms = expiresResult.value;
      }
      updateInfo(record);
      resetEditInputs();
      setEditBadge("ok", "Saved");
      toast.success("Rate limit saved");
    } catch {
      setEditBadge("bad", "Offline");
      toast.error("Save failed", { description: "Offline" });
    } finally {
      saveBtn.disabled = false;
    }
  };

  const deleteLimit = async () => {
    const token = getAdminToken();
    if (!token && !hasAdminCredential()) {
      setKernelListBadge("bad", "Missing token");
      setAuthBadge("bad", "Missing token");
      tokenInput.focus();
      return;
    }
    if (!confirm(`Delete rate limit for ${confirmLabel}?`)) return;

    setKernelListBadge("unknown", "Deleting...");
    deleteBtn.disabled = true;

    try {
      const res = await fetch(apiUrl("/admin/kernel-usage"), {
        method: "DELETE",
        headers: {
          "Content-Type": "application/json",
          Authorization: `Bearer ${token}`,
        },
        body: JSON.stringify({ owner, repo: scope === "repo" ? repo : undefined, scope }),
      });
      const data = await res.json().catch(() => null);
      if (!res.ok) {
        setKernelListBadge("bad", data?.error?.message ?? "Error");
        toast.error("Delete failed", { description: data?.error?.message ?? "Error" });
        return;
      }
      await loadKernelList();
      toast.success("Rate limit deleted");
    } catch {
      setKernelListBadge("bad", "Offline");
      toast.error("Delete failed", { description: "Offline" });
    } finally {
      deleteBtn.disabled = false;
    }
  };

  editBtn.addEventListener("click", () => {
    if (!editPanel.hidden) {
      limitInput.focus();
      return;
    }
    editPanel.hidden = false;
    editBtn.disabled = true;
    limitInput.focus();
  });

  cancelBtn.addEventListener("click", () => {
    editPanel.hidden = true;
    editBtn.disabled = false;
    resetEditInputs();
  });

  saveBtn.addEventListener("click", () => {
    void saveEdits();
  });

  preset1m.addEventListener("click", () => {
    windowInput.value = "60000";
    setEditBadge("unknown", "Editing...");
  });
  preset1h.addEventListener("click", () => {
    windowInput.value = "3600000";
    setEditBadge("unknown", "Editing...");
  });
  preset1d.addEventListener("click", () => {
    windowInput.value = "86400000";
    setEditBadge("unknown", "Editing...");
  });
  preset1w.addEventListener("click", () => {
    windowInput.value = "604800000";
    setEditBadge("unknown", "Editing...");
  });

  deleteBtn.addEventListener("click", () => {
    void deleteLimit();
  });

  limitInput.addEventListener("input", () => setEditBadge("unknown", "Editing..."));
  windowInput.addEventListener("input", () => setEditBadge("unknown", "Editing..."));
  expiresInput.addEventListener("input", () => setEditBadge("unknown", "Editing..."));
  neverInput.addEventListener("change", () => {
    expiresInput.disabled = neverInput.checked;
    if (neverInput.checked) expiresInput.value = "";
    setEditBadge("unknown", "Editing...");
  });

  return row;
};

const renderKernelList = (records, policyState = kernelPolicyState) => {
  kernelList.textContent = "";
  const { repo } = normalizeKernelListRecords(records);
  const allGroups = buildKernelGroups(records);
  const totalOrgCount = allGroups.length;
  const totalRepoCount = repo.length;

  if (totalOrgCount === 0 && totalRepoCount === 0) {
    setKernelListMessage("No analytics or rate limits yet.");
    updateKernelAttention({ total: 0, unbounded: 0 }, policyState);
    return { orgTotal: 0, repoTotal: 0, orgVisible: 0, repoVisible: 0 };
  }

  const filtered = applyKernelFilters(records);
  const visibleGroups = buildKernelGroups(filtered);
  if (visibleGroups.length === 0 && filtered.repo.length === 0) {
    setKernelListMessage("No matches.");
    updateKernelAttention({ total: 0, unbounded: 0 }, policyState);
    return {
      orgTotal: totalOrgCount,
      repoTotal: totalRepoCount,
      orgVisible: 0,
      repoVisible: 0,
    };
  }

  const sortedGroups = sortKernelGroups(visibleGroups);
  sortedGroups.forEach((group, index) => {
    const policyAvailableOrg = policyState?.orgAvailable !== false;
    const orgRecord = group.org ?? { owner: group.owner, repo: "", usage: null };
    const orgHasPolicy = policyAvailableOrg && typeof orgRecord?.usage_limit_requests === "number";
    const orgSummaryRow = buildKernelOrgSummaryRow(group);
    const groupTile = orgHasPolicy
      ? buildKernelPolicyTile(orgRecord, {
          owner: group.owner,
          repo: "",
          scope: "org",
          titleText: group.owner || "unknown",
          index,
          summaryRow: orgSummaryRow,
          showDetails: false,
        })
      : buildKernelPolicyPlaceholder(orgRecord, {
          owner: group.owner,
          repo: "",
          scope: "org",
          titleText: group.owner || "unknown",
          index,
          summaryRow: orgSummaryRow,
          showDetails: false,
          policyAvailable: policyAvailableOrg,
        });

    if (!groupTile) return;
    groupTile.dataset.group = "org";

    const repos = sortKernelRepoRecords(group.repos);
    if (repos.length) {
      const policyAvailableRepo = policyState?.repoAvailable !== false;
      const sublist = document.createElement("div");
      sublist.dataset.sublist = "repos";
      sublist.setAttribute("role", "list");
      repos.forEach((record, repoIndex) => {
        const repoName = getKernelRecordRepo(record) || "unknown";
        const repoHasPolicy = policyAvailableRepo && typeof record?.usage_limit_requests === "number";
        const tile = repoHasPolicy
          ? buildKernelPolicyTile(record, {
              owner: group.owner,
              repo: repoName,
              scope: "repo",
              titleText: repoName,
              index: repoIndex,
              isSubtile: true,
              showDetails: true,
            })
          : buildKernelPolicyPlaceholder(record, {
              owner: group.owner,
              repo: repoName,
              scope: "repo",
              titleText: repoName,
              index: repoIndex,
              isSubtile: true,
              showDetails: true,
              policyAvailable: policyAvailableRepo,
            });
        if (tile) sublist.appendChild(tile);
      });

      const accordion = document.createElement("details");
      accordion.dataset.kernelRepos = group.owner || "unknown";
      const existing = kernelOrgRepoAccordionState.get(group.owner);
      accordion.open = existing === true;

      const summary = document.createElement("summary");
      summary.dataset.kernelReposTitle = "title";
      const label = document.createElement("span");
      label.dataset.kernelReposLabel = "label";
      label.textContent = "Repos";
      const meta = document.createElement("span");
      meta.dataset.kernelReposMeta = "meta";
      meta.textContent = formatPlural(repos.length, "repo");
      summary.appendChild(label);
      summary.appendChild(meta);
      accordion.appendChild(summary);
      accordion.appendChild(sublist);

      accordion.addEventListener("toggle", () => {
        kernelOrgRepoAccordionState.set(group.owner, accordion.open);
      });

      groupTile.appendChild(accordion);
    }
    kernelList.appendChild(groupTile);
  });

  const summary = summarizeKernelPolicyCoverage(filtered.repo, policyState);
  updateKernelAttention(summary, policyState);

  return {
    orgTotal: totalOrgCount,
    repoTotal: totalRepoCount,
    orgVisible: visibleGroups.length,
    repoVisible: filtered.repo.length,
  };
};

const appendMetaItem = (container, label, value, options = {}) => {
  const item = document.createElement("div");
  item.dataset.metaItem = "usage";
  if (options.state) item.dataset.state = options.state;

  const labelEl = document.createElement("span");
  labelEl.dataset.metaLabel = "label";
  labelEl.textContent = label;

  const valueEl = document.createElement("span");
  valueEl.dataset.metaValue = "value";
  if (options.mono) valueEl.dataset.mono = "true";
  const displayValue = options.display ?? value;
  valueEl.textContent = displayValue;
  if (options.title) valueEl.title = options.title;
  else if (displayValue.length > 24) valueEl.title = value;

  item.appendChild(labelEl);
  item.appendChild(valueEl);
  container.appendChild(item);
};

const appendKeyInfo = (container, label, value, options = {}) => {
  const item = document.createElement("div");
  item.dataset.keyInfoItem = "item";
  if (options.state) item.dataset.state = options.state;

  const labelEl = document.createElement("span");
  labelEl.dataset.keyInfoLabel = "label";
  labelEl.textContent = label;

  const valueEl = document.createElement("span");
  valueEl.dataset.keyInfoValue = "value";
  if (options.mono) valueEl.dataset.mono = "true";
  valueEl.textContent = value;
  if (options.title) valueEl.title = options.title;

  item.appendChild(labelEl);
  item.appendChild(valueEl);
  container.appendChild(item);
  return { item, valueEl };
};

const normalizeKernelPubKeyAppId = (value) => {
  if (typeof value !== "string") return null;
  const trimmed = value.trim();
  if (!trimmed) return null;
  const parsed = Number(trimmed);
  if (!Number.isFinite(parsed) || !Number.isInteger(parsed) || parsed <= 0) return null;
  return parsed;
};

const normalizeKernelPubKeyOwner = (value) => {
  if (typeof value !== "string") return null;
  const trimmed = value.trim();
  return trimmed ? trimmed : null;
};

const normalizeKernelPubKeyPem = (value) => {
  if (typeof value !== "string") return null;
  const trimmed = value.trim();
  if (!trimmed) return null;
  if (!trimmed.startsWith("-----BEGIN PUBLIC KEY-----") || !trimmed.endsWith("-----END PUBLIC KEY-----")) return null;
  return trimmed;
};

const renderKernelPubKeys = (records) => {
  kernelPubKeysList.textContent = "";
  if (!Array.isArray(records) || records.length === 0) {
    setKernelPubKeysMessage("No kernel attestation keys yet.");
    return;
  }

  const sorted = [...records].sort((a, b) => {
    const aId = typeof a?.app_id === "number" ? a.app_id : 0;
    const bId = typeof b?.app_id === "number" ? b.app_id : 0;
    return aId - bId;
  });

  sorted.forEach((record, index) => {
    if (!record || typeof record !== "object") return;
    const appId = typeof record.app_id === "number" ? Math.trunc(record.app_id) : null;
    const owner = typeof record.owner === "string" ? record.owner : "";
    const pem = typeof record.pem === "string" ? record.pem : "";
    const addedAt = typeof record.added_at_ms === "number" ? record.added_at_ms : null;

    const row = document.createElement("article");
    row.dataset.key = "kernel-pubkey";
    row.dataset.state = "active";
    row.style.setProperty("--i", index);

    const main = document.createElement("div");
    main.dataset.keyMain = "main";

    const header = document.createElement("div");
    header.dataset.keyHeader = "header";

    const title = document.createElement("div");
    title.dataset.keyTitle = "title";
    title.textContent = appId ? `App ${appId}` : "App ID unknown";

    const controls = document.createElement("div");
    controls.dataset.keyControls = "controls";

    const actionRow = document.createElement("div");
    actionRow.dataset.actionRow = "actions";

    const deleteBtn = document.createElement("button");
    deleteBtn.type = "button";
    deleteBtn.dataset.variant = "danger";
    applyIconButton(deleteBtn, "trash", appId ? `Delete App ${appId}` : "Delete kernel attestation key");

    actionRow.appendChild(deleteBtn);
    controls.appendChild(actionRow);
    header.appendChild(title);
    header.appendChild(controls);

    const infoRow = document.createElement("div");
    infoRow.dataset.keyInfo = "info";
    appendKeyInfo(infoRow, "Owner", formatOptionalText(owner));
    appendKeyInfo(infoRow, "Added", formatDate(addedAt));

    main.appendChild(header);
    main.appendChild(infoRow);

    if (pem) {
      const details = document.createElement("details");
      details.dataset.usage = "details";

      const summary = document.createElement("summary");
      summary.dataset.usageTitle = "title";

      const label = document.createElement("span");
      label.dataset.usageLabel = "label";
      label.textContent = "Attestation key";

      const summaryMeta = document.createElement("span");
      summaryMeta.dataset.usageSummary = "summary";
      summaryMeta.textContent = formatPemPreview(pem) || "View PEM";

      summary.appendChild(label);
      summary.appendChild(summaryMeta);
      details.appendChild(summary);

      const pre = document.createElement("pre");
      pre.dataset.code = "pem";
      pre.textContent = pem;
      details.appendChild(pre);

      main.appendChild(details);
    }

    row.appendChild(main);
    kernelPubKeysList.appendChild(row);

    if (appId) {
      deleteBtn.addEventListener("click", () => {
        void deleteKernelPubKey(appId, deleteBtn);
      });
    } else {
      deleteBtn.disabled = true;
    }
  });

  updateAccessPubkeysSummary();
};

const refreshKernelPubKeys = async () => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKernelPubKeysBadge("bad", "Missing token");
    setKernelPubKeysMessage("Sign in with Passport to load kernel attestation keys.");
    updateAccessPubkeysSummary();
    return;
  }

  if (kernelPubKeysLoading) return;
  kernelPubKeysLoading = true;
  setKernelPubKeysBadge("unknown", kernelPubKeysLoadedAt ? "Cached · refreshing" : "Loading...");

  try {
    const res = await fetch(apiUrl("/admin/kernel-pubkeys"), {
      headers: { Authorization: `Bearer ${token}` },
      cache: "no-store",
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      if (kernelPubKeysLoadedAt) {
        setKernelPubKeysBadge("unknown", "Cached · refresh unavailable");
        return;
      }
      setKernelPubKeysBadge("bad", data?.error?.message ?? "Error");
      setKernelPubKeysMessage("Failed to load kernel attestation keys.");
      return;
    }

    const records = Array.isArray(data?.data) ? data.data : [];
    kernelPubKeys = records;
    kernelPubKeysLoadedAt = Date.now();
    renderKernelPubKeys(records);
    setKernelPubKeysBadge("ok", `${records.length} key${records.length === 1 ? "" : "s"}`);
  } catch {
    if (kernelPubKeysLoadedAt) {
      setKernelPubKeysBadge("unknown", "Cached · offline");
      return;
    }
    kernelPubKeys = [];
    setKernelPubKeysBadge("bad", "Offline");
    setKernelPubKeysMessage("Failed to load kernel attestation keys.");
  } finally {
    kernelPubKeysLoading = false;
    updateAccessPubkeysSummary();
  }
};

const ensureKernelPubKeysLoaded = async () => {
  if (currentAdminView !== "pubkeys") return;
  if (kernelPubKeysLoading) return;
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKernelPubKeysBadge("bad", "Missing token");
    setKernelPubKeysMessage("Sign in with Passport to load kernel attestation keys.");
    updateAccessPubkeysSummary();
    return;
  }
  if (kernelPubKeysLoadedAt && Date.now() - kernelPubKeysLoadedAt < 10_000) {
    setKernelPubKeysBadge("ok", `${kernelPubKeys.length} key${kernelPubKeys.length === 1 ? "" : "s"}`);
    updateAccessPubkeysSummary();
    return;
  }
  await refreshKernelPubKeys();
};

const createKernelPubKey = async () => {
  if (kernelPubKeysSaving) return;
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKernelPubKeyCreateBadge("bad", "Missing token");
    setAuthBadge("bad", "Missing token");
    tokenInput.focus();
    return;
  }

  const appIdRaw = kernelPubKeyAppIdInput.value;
  const appId = normalizeKernelPubKeyAppId(appIdRaw);
  if (!appId) {
    setKernelPubKeyCreateBadge("bad", appIdRaw.trim() ? "App ID must be a number" : "App ID required");
    kernelPubKeyAppIdInput.focus();
    return;
  }

  const pemRaw = kernelPubKeyPemInput.value;
  const pem = normalizeKernelPubKeyPem(pemRaw);
  if (!pem) {
    setKernelPubKeyCreateBadge("bad", pemRaw.trim() ? "Invalid PEM" : "PEM required");
    kernelPubKeyPemInput.focus();
    return;
  }

  const owner = normalizeKernelPubKeyOwner(kernelPubKeyOwnerInput.value);

  kernelPubKeysSaving = true;
  kernelPubKeyCreateBtn.disabled = true;
  setKernelPubKeyCreateBadge("unknown", "Saving...");

  try {
    const payload = { app_id: appId, pem };
    if (owner) payload.owner = owner;

    const res = await fetch(apiUrl("/admin/kernel-pubkeys"), {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        Authorization: `Bearer ${token}`,
      },
      body: JSON.stringify(payload),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      setKernelPubKeyCreateBadge("bad", data?.error?.message ?? "Error");
      return;
    }

    resetKernelPubKeyForm();
    setKernelPubKeyCreateBadge("ok", "Saved");
    await refreshKernelPubKeys();
  } catch {
    setKernelPubKeyCreateBadge("bad", "Offline");
  } finally {
    kernelPubKeysSaving = false;
    kernelPubKeyCreateBtn.disabled = false;
  }
};

const deleteKernelPubKey = async (appId, button) => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKernelPubKeysBadge("bad", "Missing token");
    setAuthBadge("bad", "Missing token");
    tokenInput.focus();
    return;
  }
  if (!confirm(`Delete kernel attestation key for App ${appId}?`)) return;

  setKernelPubKeysBadge("unknown", "Deleting...");
  if (button) button.disabled = true;

  try {
    const url = new URL(apiUrl("/admin/kernel-pubkeys"));
    url.searchParams.set("app_id", String(appId));
    const res = await fetch(url.toString(), {
      method: "DELETE",
      headers: {
        Authorization: `Bearer ${token}`,
      },
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      setKernelPubKeysBadge("bad", data?.error?.message ?? "Error");
      return;
    }
    await refreshKernelPubKeys();
  } catch {
    setKernelPubKeysBadge("bad", "Offline");
  } finally {
    if (button) button.disabled = false;
  }
};

const appendUsagePill = (container, label, value = "", options = {}) => {
  const pill = document.createElement("span");
  pill.dataset.usagePill = "pill";
  if (options.state) pill.dataset.state = options.state;
  pill.textContent = value ? `${label} ${value}` : label;
  if (options.title) pill.title = options.title;
  container.appendChild(pill);
};

const SPARKLINE_MIN_WIDTH = 240;
const SPARKLINE_HEIGHT = 96;
const SPARKLINE_PAD_Y = 6;
const buildUsageSparkline = (usage, options = {}) => {
  const dailyKey = options.dailyKey ?? "daily_requests";
  const daily = Array.isArray(usage?.[dailyKey]) ? usage[dailyKey] : null;
  if (!daily || daily.length === 0) return null;

  const values = daily.map((value) =>
    typeof value === "number" && Number.isFinite(value) && value > 0 ? Math.trunc(value) : 0
  );
  const count = values.length;
  if (!count) return null;

  const dayWidth = count >= 90 ? 8 : count >= 60 ? 10 : count >= 30 ? 12 : count >= 14 ? 16 : 22;
  const width = Math.max(SPARKLINE_MIN_WIDTH, count * dayWidth);
  const height = SPARKLINE_HEIGHT;
  const padX = Math.min(10, Math.max(4, Math.round(width * 0.02)));
  const plotWidth = Math.max(1, width - padX * 2);
  const maxValue = Math.max(...values);
  const sorted = [...values].sort((a, b) => a - b);
  const p90 = sorted[Math.floor((sorted.length - 1) * 0.9)] ?? maxValue;
  const p50 = sorted[Math.floor((sorted.length - 1) * 0.5)] ?? p90;
  const spread = Math.max(1, p90 - p50);
  let scaleMax = maxValue;
  if (maxValue > p90 + spread * 1.5) {
    scaleMax = p90 + spread;
  }
  scaleMax = Math.max(1, scaleMax);
  const padTop = SPARKLINE_PAD_Y;
  const padBottom = SPARKLINE_PAD_Y;
  const drawHeight = height - padTop - padBottom;
  const baseline = height - padBottom;
  const stepX = count === 1 ? 0 : plotWidth / (count - 1);

  const points = values.map((value, index) => {
    const clampedValue = Math.min(value, scaleMax);
    const ratio = scaleMax === 0 ? 0 : clampedValue / scaleMax;
    const y = baseline - ratio * drawHeight;
    const x = count === 1 ? width / 2 : padX + index * stepX;
    return { x, y, value, clamped: value > scaleMax };
  });

  const linePath = points.map((point, index) => `${index === 0 ? "M" : "L"}${point.x},${point.y}`).join(" ");
  const areaPath = `${linePath} L ${points[points.length - 1].x},${baseline} L ${points[0].x},${baseline} Z`;

  const avgWindow = Math.min(7, Math.max(3, Math.round(count / 12)));
  const avgValues = values.map((_, index) => {
    const start = Math.max(0, index - avgWindow + 1);
    const slice = values.slice(start, index + 1);
    return slice.reduce((sum, value) => sum + value, 0) / slice.length;
  });
  const avgPoints = avgValues.map((value, index) => {
    const clampedValue = Math.min(value, scaleMax);
    const ratio = scaleMax === 0 ? 0 : clampedValue / scaleMax;
    const y = baseline - ratio * drawHeight;
    const x = count === 1 ? width / 2 : padX + index * stepX;
    return { x, y };
  });
  const avgPath = avgPoints.map((point, index) => `${index === 0 ? "M" : "L"}${point.x},${point.y}`).join(" ");

  const svg = document.createElementNS("http://www.w3.org/2000/svg", "svg");
  svg.setAttribute("viewBox", `0 0 ${width} ${height}`);
  svg.setAttribute("width", String(width));
  svg.setAttribute("height", String(height));
  svg.setAttribute("preserveAspectRatio", "none");
  svg.setAttribute("role", "img");
  svg.setAttribute("aria-label", `Last ${count} days ${options.ariaLabel ?? "requests"}`);

  [0.25, 0.5, 0.75].forEach((offset) => {
    const y = baseline - drawHeight * offset;
    const line = document.createElementNS("http://www.w3.org/2000/svg", "line");
    line.setAttribute("x1", "0");
    line.setAttribute("x2", String(width));
    line.setAttribute("y1", String(y));
    line.setAttribute("y2", String(y));
    line.dataset.usageSparkGrid = "line";
    svg.appendChild(line);
  });

  if (count >= 14) {
    for (let i = 6; i < count; i += 7) {
      const x = padX + i * stepX;
      const line = document.createElementNS("http://www.w3.org/2000/svg", "line");
      line.setAttribute("x1", String(x));
      line.setAttribute("x2", String(x));
      line.setAttribute("y1", String(padTop));
      line.setAttribute("y2", String(baseline));
      line.dataset.usageSparkGrid = "vertical";
      svg.appendChild(line);
    }
  }

  const area = document.createElementNS("http://www.w3.org/2000/svg", "path");
  area.setAttribute("d", areaPath);
  area.style.fill = "var(--accent)";
  area.setAttribute("fill-opacity", "0.2");
  area.dataset.usageSparkArea = "area";
  svg.appendChild(area);

  const avgPathEl = document.createElementNS("http://www.w3.org/2000/svg", "path");
  avgPathEl.setAttribute("d", avgPath);
  avgPathEl.setAttribute("fill", "none");
  avgPathEl.style.stroke = "var(--muted-2)";
  avgPathEl.setAttribute("stroke-width", "1.6");
  avgPathEl.setAttribute("stroke-linecap", "round");
  avgPathEl.setAttribute("stroke-linejoin", "round");
  avgPathEl.dataset.usageSparkTrend = "trend";
  svg.appendChild(avgPathEl);

  const linePathEl = document.createElementNS("http://www.w3.org/2000/svg", "path");
  linePathEl.setAttribute("d", linePath);
  linePathEl.setAttribute("fill", "none");
  linePathEl.style.stroke = "var(--accent)";
  linePathEl.setAttribute("stroke-width", "2.2");
  linePathEl.setAttribute("stroke-linecap", "round");
  linePathEl.setAttribute("stroke-linejoin", "round");
  linePathEl.dataset.usageSparkLine = "line";
  svg.appendChild(linePathEl);

  const scaleMaxLabel = Math.max(1, Math.round(scaleMax));
  const formattedScaleMax =
    typeof options.formatScaleMax === "function"
      ? options.formatScaleMax(scaleMaxLabel)
      : formatCompactNumber(scaleMaxLabel);
  const maxLabel = maxValue > scaleMax ? `Max ${formattedScaleMax}+` : `Max ${formattedScaleMax}`;

  const container = document.createElement("div");
  container.dataset.usageSpark = "spark";
  container.style.setProperty("--spark-days", String(count));
  container.style.setProperty("--spark-height", `${height}px`);

  const scaleRow = document.createElement("div");
  scaleRow.dataset.usageSparkScale = "scale";
  scaleRow.textContent = maxLabel;
  container.appendChild(scaleRow);

  const chart = document.createElement("div");
  chart.dataset.usageSparkChart = "chart";
  chart.appendChild(svg);
  container.appendChild(chart);

  const axis = document.createElement("div");
  axis.dataset.usageSparkAxis = "axis";
  if (count > 1) {
    const startLabel = document.createElement("span");
    startLabel.textContent = `Last ${count}d`;
    axis.appendChild(startLabel);
  } else {
    axis.dataset.single = "true";
  }
  const endLabel = document.createElement("span");
  endLabel.textContent = "Today";
  axis.appendChild(endLabel);
  container.appendChild(axis);
  return container;
};

const appendUsageSeries = (container, label, sparkline) => {
  if (!sparkline) return;
  const section = document.createElement("section");
  section.dataset.usageSeries = "series";

  const title = document.createElement("h4");
  title.dataset.usageSeriesTitle = "title";
  title.textContent = label;

  section.appendChild(title);
  section.appendChild(sparkline);
  container.appendChild(section);
};

const buildUsageSummary = (usage) => {
  const summary = document.createElement("div");
  summary.dataset.usageSummary = "summary";

  if (usage === undefined) {
    appendUsagePill(summary, "Unavailable");
    return summary;
  }
  if (usage === null) {
    appendUsagePill(summary, "No data");
    return summary;
  }
  if (typeof usage !== "object") {
    appendUsagePill(summary, "Unavailable");
    return summary;
  }

  if (Object.keys(usage).length === 0) {
    appendUsagePill(summary, "No data");
    return summary;
  }

  if (Object.prototype.hasOwnProperty.call(usage, "request_count")) {
    appendUsagePill(summary, "Requests", formatCompactNumber(usage.request_count), {
      title: formatNumber(usage.request_count),
    });
    appendUsagePill(summary, "Limit", toNumber(usage.limit) === -1 ? "Unlimited" : formatCompactNumber(usage.limit));
    appendUsagePill(summary, "Resets", formatDate(usage.reset_at_ms));
    return summary;
  }

  appendUsagePill(summary, "Requests", formatCompactNumber(usage.total_requests), {
    title: formatNumber(usage.total_requests),
  });
  appendUsagePill(summary, "Tokens", formatCompactNumber(usage.total_tokens), {
    title: formatNumber(usage.total_tokens),
  });
  appendUsagePill(summary, "Last", formatDate(usage.last_seen_at_ms));

  if (Object.prototype.hasOwnProperty.call(usage, "metered_fallback_requests")) {
    appendUsagePill(summary, "Metered", formatCompactNumber(usage.metered_fallback_requests), {
      title: `${formatNumber(usage.metered_fallback_requests)} fallback requests`,
    });
  }
  if (Object.prototype.hasOwnProperty.call(usage, "metered_spend_microcredits")) {
    appendUsagePill(summary, "Spend", formatMicrocreditsAsCredits(usage.metered_spend_microcredits), {
      title: `${formatNumber(usage.metered_spend_microcredits)} microcredits`,
    });
  }

  const errorCount = toNumber(usage.error_requests);
  if (errorCount > 0) {
    appendUsagePill(summary, "Errors", formatCompactNumber(errorCount), {
      state: "bad",
      title: formatNumber(errorCount),
    });
  }

  return summary;
};

const buildUsageDetails = (usage, options = {}) => {
  const labelText = options.label ?? "Analytics";
  const unavailableText = options.unavailable ?? "Analytics unavailable.";
  const emptyText = options.empty ?? "No analytics yet.";

  const usageSection = document.createElement("details");
  usageSection.dataset.usage = "details";

  const usageTitle = document.createElement("summary");
  usageTitle.dataset.usageTitle = "title";

  const usageLabel = document.createElement("span");
  usageLabel.dataset.usageLabel = "label";
  usageLabel.textContent = labelText;

  usageTitle.appendChild(usageLabel);
  usageTitle.appendChild(buildUsageSummary(usage));
  usageSection.appendChild(usageTitle);

  if (usage && typeof usage === "object" && Object.prototype.hasOwnProperty.call(usage, "request_count")) {
    const usageList = document.createElement("div");
    usageList.dataset.usageList = "list";
    appendMetaItem(usageList, "Requests", formatNumber(usage.request_count));
    appendMetaItem(usageList, "Limit", toNumber(usage.limit) === -1 ? "Unlimited" : formatNumber(usage.limit));
    appendMetaItem(usageList, "Resets", formatDate(usage.reset_at_ms));
    usageSection.appendChild(usageList);
    return usageSection;
  }

  const sparkline = buildUsageSparkline(usage);
  if (sparkline) usageSection.appendChild(sparkline);
  appendUsageSeries(
    usageSection,
    "Daily Metered fallbacks",
    buildUsageSparkline(usage, {
      dailyKey: "daily_metered_fallback_requests",
      ariaLabel: "Metered fallback requests",
    })
  );
  appendUsageSeries(
    usageSection,
    "Daily Metered spend",
    buildUsageSparkline(usage, {
      dailyKey: "daily_metered_spend_microcredits",
      ariaLabel: "Metered spend",
      formatScaleMax: formatMicrocreditsAsCredits,
    })
  );

  if (usage === undefined) {
    const empty = document.createElement("div");
    empty.dataset.usageEmpty = "empty";
    empty.textContent = unavailableText;
    usageSection.appendChild(empty);
  } else if (usage === null) {
    const empty = document.createElement("div");
    empty.dataset.usageEmpty = "empty";
    empty.textContent = emptyText;
    usageSection.appendChild(empty);
  } else if (typeof usage !== "object") {
    const empty = document.createElement("div");
    empty.dataset.usageEmpty = "empty";
    empty.textContent = unavailableText;
    usageSection.appendChild(empty);
  } else if (Object.keys(usage).length === 0) {
    const empty = document.createElement("div");
    empty.dataset.usageEmpty = "empty";
    empty.textContent = emptyText;
    usageSection.appendChild(empty);
  } else {
    const usageList = document.createElement("div");
    usageList.dataset.usageList = "list";
    appendMetaItem(usageList, "Requests", formatNumber(usage.total_requests));
    appendMetaItem(usageList, "Completed", formatNumber(usage.completed_requests));
    const errorCount = toNumber(usage.error_requests);
    appendMetaItem(usageList, "Errors", formatNumber(errorCount), { state: errorCount > 0 ? "bad" : "" });
    appendMetaItem(usageList, "Stream", formatNumber(usage.stream_requests));
    appendMetaItem(usageList, "Tokens in", formatNumber(usage.input_tokens));
    appendMetaItem(usageList, "Tokens out", formatNumber(usage.output_tokens));
    appendMetaItem(usageList, "Tokens total", formatNumber(usage.total_tokens));
    appendMetaItem(usageList, "First seen", formatDate(usage.first_seen_at_ms));
    appendMetaItem(usageList, "Last seen", formatDate(usage.last_seen_at_ms));
    appendMetaItem(usageList, "Last model", formatOptionalText(usage.last_model), { mono: true });
    appendMetaItem(usageList, "Last reasoning", formatOptionalText(usage.last_reasoning), { mono: true });
    appendMetaItem(usageList, "Last route", formatOptionalText(usage.last_route));
    if (Object.prototype.hasOwnProperty.call(usage, "metered_fallback_requests")) {
      appendMetaItem(usageList, "Metered fallbacks", formatNumber(usage.metered_fallback_requests));
    }
    if (Object.prototype.hasOwnProperty.call(usage, "metered_input_tokens")) {
      appendMetaItem(usageList, "Metered tokens in", formatNumber(usage.metered_input_tokens));
    }
    if (Object.prototype.hasOwnProperty.call(usage, "metered_output_tokens")) {
      appendMetaItem(usageList, "Metered tokens out", formatNumber(usage.metered_output_tokens));
    }
    if (Object.prototype.hasOwnProperty.call(usage, "metered_total_tokens")) {
      appendMetaItem(usageList, "Metered tokens total", formatNumber(usage.metered_total_tokens));
    }
    if (Object.prototype.hasOwnProperty.call(usage, "metered_spend_microcredits")) {
      appendMetaItem(usageList, "Metered spend", formatMicrocreditsAsCredits(usage.metered_spend_microcredits), {
        title: `${formatNumber(usage.metered_spend_microcredits)} microcredits`,
      });
    }
    usageSection.appendChild(usageList);
  }

  return usageSection;
};

const normalizeFiniteNumber = (value) => {
  if (typeof value !== "number" || !Number.isFinite(value)) return null;
  return value;
};

const normalizeOptionalString = (value) => {
  if (typeof value !== "string") return null;
  const normalized = value.trim();
  return normalized || null;
};

const normalizeApiKeyRequestLogRecord = (record) => {
  if (!record || typeof record !== "object") return null;

  const startedAtMs = normalizeFiniteNumber(record.started_at_ms);
  const createdAtMs = normalizeFiniteNumber(record.created_at_ms) ?? startedAtMs;
  const completedAtMs = normalizeFiniteNumber(record.completed_at_ms);
  const dispatchedAtMs = normalizeFiniteNumber(record.dispatched_at_ms);
  const terminalAtMs = normalizeFiniteNumber(record.terminal_at_ms);
  const settledAtMs = normalizeFiniteNumber(record.settled_at_ms);
  const updatedAtMs = normalizeFiniteNumber(record.updated_at_ms);
  const lastReconciliationAtMs = normalizeFiniteNumber(record.last_reconciliation_at_ms);
  const statusCode = normalizeFiniteNumber(record.status_code);
  const method = typeof record.method === "string" ? record.method.trim().toUpperCase() : "";
  const route = typeof record.route === "string" ? record.route.trim() : "";
  const path = typeof record.path === "string" ? record.path.trim() : "";
  const stream = record.stream === true;
  const model = typeof record.model === "string" ? record.model.trim() : "";
  const reasoning = typeof record.reasoning === "string" ? record.reasoning.trim() : "";

  return {
    id:
      typeof record.id === "string" && record.id.trim()
        ? record.id.trim()
        : `${route || "request"}-${createdAtMs || Date.now()}`,
    created_at_ms: createdAtMs === null ? null : Math.trunc(createdAtMs),
    started_at_ms: startedAtMs === null ? null : Math.trunc(startedAtMs),
    completed_at_ms: completedAtMs === null ? null : Math.trunc(completedAtMs),
    dispatched_at_ms: dispatchedAtMs === null ? null : Math.trunc(dispatchedAtMs),
    terminal_at_ms: terminalAtMs === null ? null : Math.trunc(terminalAtMs),
    settled_at_ms: settledAtMs === null ? null : Math.trunc(settledAtMs),
    updated_at_ms: updatedAtMs === null ? null : Math.trunc(updatedAtMs),
    last_reconciliation_at_ms: lastReconciliationAtMs === null ? null : Math.trunc(lastReconciliationAtMs),
    latency_ms: normalizeFiniteNumber(record.latency_ms),
    status_code: statusCode === null ? null : Math.trunc(statusCode),
    method: method || "GET",
    route: route || "unknown",
    path: path || null,
    stream,
    model: model || null,
    reasoning: reasoning || null,
    provider: normalizeOptionalString(record.provider),
    fallback_reason: normalizeOptionalString(record.fallback_reason),
    provider_request_id: normalizeOptionalString(record.provider_request_id),
    input_tokens: normalizeFiniteNumber(record.input_tokens),
    output_tokens: normalizeFiniteNumber(record.output_tokens),
    provider_quota: normalizeFiniteNumber(record.provider_quota),
    quota_per_credit: normalizeFiniteNumber(record.quota_per_credit),
    reserved_microcredits: normalizeFiniteNumber(record.reserved_microcredits),
    spend_microcredits: normalizeFiniteNumber(record.spend_microcredits),
    policy_version: normalizeOptionalString(record.policy_version),
    dispatch_state: normalizeOptionalString(record.dispatch_state),
    terminal_state: normalizeOptionalString(record.terminal_state),
    billing_state: normalizeOptionalString(record.billing_state),
    billing_status: normalizeOptionalString(record.billing_status ?? record.billing_state),
    reconciliation_attempts: normalizeFiniteNumber(record.reconciliation_attempts),
    window_reset_at_ms: normalizeFiniteNumber(record.window_reset_at_ms),
  };
};

const buildApiKeyRequestLogsPanel = (keyId) => {
  const panel = document.createElement("details");
  panel.dataset.usage = "details";
  panel.dataset.apiKeyRequestLogs = "panel";
  panel.dataset.keyId = keyId;

  const title = document.createElement("summary");
  title.dataset.usageTitle = "title";

  const label = document.createElement("span");
  label.dataset.usageLabel = "label";
  label.textContent = "Paid fallbacks";

  const summary = document.createElement("span");
  summary.dataset.usageSummary = "summary";
  summary.textContent = "Not loaded";

  const list = document.createElement("div");
  list.dataset.apiKeyRequestList = "list";

  title.appendChild(label);
  title.appendChild(summary);
  panel.appendChild(title);
  panel.appendChild(list);

  return { panel, summary, list };
};

const setRequestLogsPanelMessage = (list, summary, text, status = API_KEY_REQUEST_LOG_STATUS_OK) => {
  list.textContent = "";
  const message = document.createElement("div");
  message.dataset.usageEmpty = "empty";
  message.textContent = text;
  list.appendChild(message);
  summary.textContent = text;
  if (status === API_KEY_REQUEST_LOG_STATUS_ERROR) {
    summary.dataset.state = "bad";
  } else {
    delete summary.dataset.state;
  }
};

const createRequestLogRow = (record) => {
  const row = document.createElement("div");
  row.dataset.apiKeyRequestLog = "row";

  const statusCode = normalizeFiniteNumber(record.status_code);
  const statusState = statusCode !== null && statusCode >= 400 ? "bad" : "";
  const provider = formatOptionalText(record.provider);
  const billingStatus = formatOptionalText(record.billing_state ?? record.billing_status);
  const normalizedBillingStatus = billingStatus.toLowerCase();
  const billingState =
    normalizedBillingStatus === "pending"
      ? "warning"
      : /failed|error|unresolved/.test(normalizedBillingStatus)
        ? "bad"
        : "";
  row.dataset.provider = provider.toLowerCase();
  if (record.billing_status) row.dataset.billingStatus = normalizedBillingStatus;

  const routeText = record.path
    ? `${record.method} ${record.route} (${record.path})`
    : `${record.method} ${record.route}`;

  appendMetaItem(row, "Request", routeText, { mono: true });
  appendMetaItem(row, "Started", formatDate(record.started_at_ms ?? record.created_at_ms));
  appendMetaItem(
    row,
    "Status",
    `${statusCode === null ? "unknown" : formatNumber(statusCode)}${record.stream ? " · stream" : " · single"}`,
    {
      state: statusState,
    }
  );
  appendMetaItem(row, "Provider", provider);
  appendMetaItem(row, "Model", formatOptionalText(record.model));
  appendMetaItem(row, "Reasoning", formatOptionalText(record.reasoning));
  if (record.policy_version) {
    appendMetaItem(row, "Policy", record.policy_version, { mono: true });
  }
  if (record.dispatch_state) {
    appendMetaItem(row, "Dispatch", record.dispatch_state);
  }
  if (record.terminal_state) {
    const terminalState =
      record.terminal_state === "completed" ? "" : record.terminal_state === "pending" ? "warning" : "bad";
    appendMetaItem(row, "Terminal", record.terminal_state, {
      state: terminalState,
    });
  }
  if (record.dispatched_at_ms !== null) {
    appendMetaItem(row, "Dispatched", formatDate(record.dispatched_at_ms));
  }
  if (record.terminal_at_ms !== null) {
    appendMetaItem(row, "Terminal at", formatDate(record.terminal_at_ms));
  }
  if (record.completed_at_ms !== null) {
    appendMetaItem(row, "Completed", formatDate(record.completed_at_ms));
  }
  if (record.latency_ms !== null) {
    appendMetaItem(row, "Latency", formatWindowMs(record.latency_ms));
  }
  if (record.fallback_reason) {
    appendMetaItem(row, "Fallback reason", record.fallback_reason);
  }
  if (record.provider_request_id) {
    appendMetaItem(row, "Provider request", record.provider_request_id, { mono: true });
  }
  if (record.input_tokens !== null) {
    appendMetaItem(row, "Tokens in", formatNumber(record.input_tokens));
  }
  if (record.output_tokens !== null) {
    appendMetaItem(row, "Tokens out", formatNumber(record.output_tokens));
  }
  if (record.provider_quota !== null) {
    appendMetaItem(row, "Provider quota", formatDecimal(record.provider_quota));
  }
  if (record.quota_per_credit !== null) {
    appendMetaItem(row, "Quota per credit", formatDecimal(record.quota_per_credit));
  }
  if (record.reserved_microcredits !== null) {
    appendMetaItem(row, "Reservation", formatMicrocreditsAsCredits(record.reserved_microcredits), {
      title: `${formatNumber(record.reserved_microcredits)} microcredits`,
    });
  }
  if (record.spend_microcredits !== null) {
    appendMetaItem(row, "Exact spend", formatMicrocreditsAsCredits(record.spend_microcredits), {
      title: `${formatNumber(record.spend_microcredits)} microcredits`,
    });
  }
  if (record.billing_status) {
    appendMetaItem(row, "Billing", billingStatus, {
      state: billingState,
    });
  }
  if (record.reconciliation_attempts !== null) {
    appendMetaItem(row, "Reconciliation attempts", formatNumber(record.reconciliation_attempts));
  }
  if (record.last_reconciliation_at_ms !== null) {
    appendMetaItem(row, "Last reconciliation", formatDate(record.last_reconciliation_at_ms));
  }
  if (record.settled_at_ms !== null) {
    appendMetaItem(row, "Settled", formatDate(record.settled_at_ms));
  }
  if (record.window_reset_at_ms !== null) {
    appendMetaItem(row, "Window resets", formatDate(record.window_reset_at_ms));
  }
  if (record.updated_at_ms !== null) {
    appendMetaItem(row, "Last updated", formatDate(record.updated_at_ms));
  }

  return row;
};

const getApiKeyRequestLogsPath = (keyId) =>
  `/admin/api-keys/${encodeURIComponent(keyId)}/paid-fallbacks?limit=${API_KEY_REQUEST_LOGS_LIMIT}`;

const normalizeApiKeyRequestLogRecords = (payload) => {
  const rawRecords = Array.isArray(payload?.data) ? payload.data : [];
  return rawRecords
    .map((record) => normalizeApiKeyRequestLogRecord(record))
    .filter((record) => record && record.created_at_ms !== null);
};

const readCachedApiKeyRequestLogs = async (keyId) => {
  const cacheKey = getApiKeyRequestLogCacheKey(keyId);
  if (!cacheKey) return null;
  const snapshot = await readAdminSnapshot(getApiKeyRequestLogsPath(cacheKey));
  if (!Array.isArray(snapshot?.payload?.data)) return null;
  return {
    records: normalizeApiKeyRequestLogRecords(snapshot.payload),
    savedAt: snapshot.savedAt,
  };
};

const loadApiKeyRequestLogs = (keyId) => {
  const cacheKey = getApiKeyRequestLogCacheKey(keyId);
  if (!cacheKey) return { ok: false, records: [], error: "Missing key id" };

  const token = getAdminToken();
  if (!token && !hasAdminCredential()) return { ok: false, records: [], error: "Missing token" };

  const scope = adminCacheScope;
  const epoch = adminCacheEpoch;
  const now = Date.now();
  const cached = apiKeyRequestLogCache.get(cacheKey);
  if (
    isCurrentApiKeyRequestLogCacheEntry(cached, scope, epoch) &&
    now - cached.fetchedAt < API_KEY_REQUEST_LOGS_TTL_MS
  ) {
    return { ok: true, records: cached.records, fromCache: true };
  }

  const inFlight = apiKeyRequestLogPromises.get(cacheKey);
  if (isCurrentApiKeyRequestLogCacheEntry(inFlight, scope, epoch)) return inFlight.request;

  const inFlightEntry = { scope, epoch, request: null };

  const request = (async () => {
    try {
      const res = await fetch(apiUrl(getApiKeyRequestLogsPath(cacheKey)), {
        headers: {
          Authorization: `Bearer ${token}`,
        },
        cache: "no-store",
      });
      const data = await res.json().catch(() => null);
      if (!res.ok) {
        return {
          ok: false,
          records: [],
          error: data?.error?.message || API_KEY_REQUEST_LOG_STATUS_UNAVAILABLE,
        };
      }

      const records = normalizeApiKeyRequestLogRecords(data);

      if (isCurrentApiKeyRequestLogScope(scope, epoch)) {
        apiKeyRequestLogCache.set(cacheKey, {
          records,
          fetchedAt: Date.now(),
          scope,
          epoch,
        });
      }

      return { ok: true, records };
    } catch {
      return { ok: false, records: [], error: API_KEY_REQUEST_LOG_STATUS_UNAVAILABLE };
    } finally {
      if (apiKeyRequestLogPromises.get(cacheKey) === inFlightEntry) {
        apiKeyRequestLogPromises.delete(cacheKey);
      }
    }
  })();

  inFlightEntry.request = request;
  apiKeyRequestLogPromises.set(cacheKey, inFlightEntry);
  return request;
};

const renderApiKeyRequestLogs = (panel, list, summary, records, cacheStatus = "") => {
  panel.dataset.requestLogsState = "ready";
  if (!records.length) {
    const text = cacheStatus ? `${cacheStatus} · No paid fallbacks recorded` : "No paid fallbacks recorded";
    setRequestLogsPanelMessage(list, summary, text);
    return;
  }

  const countText = records.length === 1 ? "1 paid fallback" : `${records.length} paid fallbacks`;
  summary.textContent = `${countText} (showing last ${API_KEY_REQUEST_LOGS_LIMIT})${
    cacheStatus ? ` · ${cacheStatus}` : ""
  }`;
  delete summary.dataset.state;
  list.textContent = "";
  records.forEach((record) => {
    list.appendChild(createRequestLogRow(record));
  });
};

const hydrateApiKeyRequestLogs = async (panel, keyId) => {
  if (!panel?.dataset) return;
  const currentKeyId = panel.dataset.keyId;
  if (!currentKeyId || currentKeyId !== keyId) return;

  const scope = adminCacheScope;
  const epoch = adminCacheEpoch;
  const isCurrentPanel = () =>
    panel.isConnected && panel.dataset.keyId === currentKeyId && isCurrentApiKeyRequestLogScope(scope, epoch);
  const summary = panel.querySelector("[data-usage-summary]");
  const list = panel.querySelector("[data-api-key-request-list]");
  if (!summary || !list) return;
  if (panel.dataset.requestLogsState === "ready" && panel.dataset.requestLogsLoading !== "1") {
    const cacheKey = getApiKeyRequestLogCacheKey(currentKeyId);
    if (cacheKey) {
      const cached = apiKeyRequestLogCache.get(cacheKey);
      if (
        isCurrentApiKeyRequestLogCacheEntry(cached, scope, epoch) &&
        Date.now() - cached.fetchedAt < API_KEY_REQUEST_LOGS_TTL_MS
      )
        return;
    }
  }

  if (panel.dataset.requestLogsLoading === "1") return;
  panel.dataset.requestLogsLoading = "1";
  setRequestLogsPanelMessage(list, summary, "Loading...", API_KEY_REQUEST_LOG_STATUS_OK);
  const refresh = loadApiKeyRequestLogs(currentKeyId);
  const cached = await readCachedApiKeyRequestLogs(currentKeyId);

  if (!isCurrentPanel()) {
    panel.dataset.requestLogsLoading = "0";
    return;
  }

  if (cached) {
    renderApiKeyRequestLogs(panel, list, summary, cached.records, "Cached · refreshing");
  }

  const response = await refresh;

  if (!isCurrentPanel()) {
    panel.dataset.requestLogsLoading = "0";
    return;
  }

  if (!response.ok) {
    if (cached) {
      renderApiKeyRequestLogs(panel, list, summary, cached.records, "Cached · refresh unavailable");
      panel.dataset.requestLogsLoading = "0";
      return;
    }
    panel.dataset.requestLogsState = "error";
    setRequestLogsPanelMessage(
      list,
      summary,
      response.error || API_KEY_REQUEST_LOG_STATUS_ERROR,
      API_KEY_REQUEST_LOG_STATUS_ERROR
    );
    panel.dataset.requestLogsLoading = "0";
    return;
  }

  renderApiKeyRequestLogs(panel, list, summary, response.records || []);
  panel.dataset.requestLogsLoading = "0";
};

/** A labelled native Unlimited checkbox controlling one numeric limit input. */
const buildUnlimitedToggle = (id, controlId, labelText) => {
  const label = document.createElement("label");
  label.dataset.check = "true";
  label.dataset.unlimitedToggle = "true";
  const input = document.createElement("input");
  input.type = "checkbox";
  input.id = id;
  input.setAttribute("aria-controls", controlId);
  const text = document.createElement("span");
  text.textContent = labelText;
  label.appendChild(input);
  label.appendChild(text);
  return { label, input };
};

const renderKeys = (keys, view = "all") => {
  clearKeysListLoading();
  keysList.textContent = "";
  const statusRefreshers = [];
  let emptyMessage = null;

  keys.forEach((key, index) => {
    let statusKind = getApiKeyStatus(key);
    const keyLabel = key.name || key.id || "unnamed API key";
    const currentKeyLabel = () => key.name || key.id || keyLabel;
    const row = document.createElement("div");
    row.dataset.key = "row";
    row.dataset.state = statusKind;
    row.style.setProperty("--i", index);
    row.setAttribute("role", "listitem");

    const main = document.createElement("div");
    main.dataset.keyMain = "main";

    const header = document.createElement("header");
    header.dataset.keyHeader = "header";

    const title = document.createElement("h3");
    title.dataset.keyTitle = "title";
    title.textContent = key.name || "Untitled";

    const controls = document.createElement("div");
    controls.dataset.keyControls = "controls";

    const infoRow = document.createElement("div");
    infoRow.dataset.keyInfo = "info";
    appendKeyInfo(infoRow, "Created", formatDate(key.created_at_ms));
    const expiresInfo = appendKeyInfo(infoRow, "Expires", formatExpires(key.expires_at_ms), {
      state: statusKind === "expired" ? "bad" : "",
    });
    if (key.revoked_at_ms) {
      appendKeyInfo(infoRow, "Revoked", formatDate(key.revoked_at_ms), { state: "bad" });
    }

    const resolveKeyWindowMs = () => {
      if (typeof key.window_ms === "number" && Number.isFinite(key.window_ms)) return Math.trunc(key.window_ms);
      return DEFAULT_API_KEY_WINDOW_MS;
    };

    const getUsageInfoData = () => {
      const limitValue = typeof key.usage_limit_requests === "number" ? key.usage_limit_requests : -1;
      const current = typeof key.usage_requests === "number" ? key.usage_requests : 0;
      const windowMs = resolveKeyWindowMs();
      const limitText = limitValue === -1 ? "Unlimited" : formatNumber(limitValue);
      const usageText = limitValue === -1 ? `${formatNumber(current)}` : `${formatNumber(current)}/${limitText}`;
      const hasLimit = limitValue !== -1;
      const isNearLimit = hasLimit && limitValue > 0 && current / limitValue >= 0.8;
      const isAtLimit = hasLimit && current >= limitValue;
      const title = `${formatNumber(current)} requests${
        hasLimit ? ` of ${formatNumber(limitValue)} rate limit` : ""
      } (window ${formatWindowShort(windowMs)}, resets ${formatDate(key.usage_reset_at_ms)})`;
      const state = isAtLimit ? "bad" : isNearLimit ? "warning" : "";
      return { usageText, title, state, limitValue, windowMs };
    };

    const usageData = getUsageInfoData();
    let observedAtMs = Date.now();
    const limitState = usageData.limitValue === 0 ? "bad" : "";
    const limitInfo = appendKeyInfo(
      infoRow,
      "Request limit",
      formatLimitValue(usageData.limitValue),
      limitState ? { state: limitState } : {}
    );
    const windowInfo = appendKeyInfo(infoRow, "Window", formatWindowShort(usageData.windowMs), {
      title: formatWindowMs(usageData.windowMs),
    });
    const usageInfo = appendKeyInfo(infoRow, "Requests used", usageData.usageText, {
      state: usageData.state,
      title: usageData.title,
    });
    const resetInfo = appendKeyInfo(infoRow, "Reset at", formatDate(key.usage_reset_at_ms));
    const observedInfo = appendKeyInfo(infoRow, "Observed", formatDate(observedAtMs));

    const paidFallbackSummary = document.createElement("details");
    paidFallbackSummary.dataset.disclosure = "";
    paidFallbackSummary.dataset.paidFallbackSummary = "summary";

    const paidFallbackHeader = document.createElement("summary");
    paidFallbackHeader.dataset.paidFallbackHeader = "header";
    const paidFallbackTitle = document.createElement("span");
    paidFallbackTitle.dataset.paidFallbackTitle = "title";
    paidFallbackTitle.textContent = "Metered paid overflow";
    const paidFallbackStatus = document.createElement("span");
    paidFallbackStatus.dataset.badge = "status";
    paidFallbackHeader.appendChild(paidFallbackTitle);
    paidFallbackHeader.appendChild(paidFallbackStatus);

    const paidFallbackInfo = document.createElement("div");
    paidFallbackInfo.dataset.keyInfo = "info";
    paidFallbackInfo.dataset.paidFallbackInfo = "info";
    const paidLimitInfo = appendKeyInfo(paidFallbackInfo, "Window cap", "unknown");
    const paidSpentInfo = appendKeyInfo(paidFallbackInfo, "Settled credits", "unknown");
    const paidReservedInfo = appendKeyInfo(paidFallbackInfo, "Reserved credits", "unknown");
    const paidPendingInfo = appendKeyInfo(paidFallbackInfo, "Pending requests", "unknown");
    const paidResetInfo = appendKeyInfo(paidFallbackInfo, "Window resets", "unknown");
    const lifetimeSpendInfo = appendKeyInfo(paidFallbackInfo, "Lifetime spend", "unknown");
    const fallbackCountInfo = appendKeyInfo(paidFallbackInfo, "Fallbacks", "unknown");
    const meteredWindowCountInfo = appendKeyInfo(paidFallbackInfo, "Metered 2 window requests", "unknown");
    const surplusWindowCountInfo = appendKeyInfo(paidFallbackInfo, "Metered 1 window requests", "unknown");
    const meteredWindowSpendInfo = appendKeyInfo(paidFallbackInfo, "Metered 2 window spend", "unknown");
    const surplusWindowSpendInfo = appendKeyInfo(paidFallbackInfo, "Metered 1 window spend", "unknown");

    paidFallbackSummary.appendChild(paidFallbackHeader);
    paidFallbackSummary.appendChild(paidFallbackInfo);

    const updatePaidFallbackInfo = () => {
      const enabled = key.paid_fallback_enabled === true;
      const limit = normalizeFiniteNumber(key.paid_fallback_limit_credits) ?? 0;
      const spent = normalizeFiniteNumber(key.paid_fallback_spent_credits) ?? 0;
      const reserved = normalizeFiniteNumber(key.paid_fallback_reserved_credits) ?? 0;
      const usage = key.usage && typeof key.usage === "object" ? key.usage : null;
      const providerUsage =
        key.paid_fallback_provider_usage && typeof key.paid_fallback_provider_usage === "object"
          ? key.paid_fallback_provider_usage
          : null;
      const meteredUsage =
        providerUsage?.metered && typeof providerUsage.metered === "object" ? providerUsage.metered : null;
      const surplusUsage =
        providerUsage?.surplus && typeof providerUsage.surplus === "object" ? providerUsage.surplus : null;

      paidFallbackStatus.dataset.state = enabled ? "ok" : "unknown";
      paidFallbackStatus.textContent = enabled ? "Enabled" : "Disabled";
      paidFallbackSummary.dataset.state = enabled ? "enabled" : "disabled";
      paidLimitInfo.valueEl.textContent = enabled ? formatPaidFallbackLimit(limit) : "Not enabled";
      paidSpentInfo.valueEl.textContent = formatCredits(spent);
      paidReservedInfo.valueEl.textContent = formatCredits(reserved);
      paidPendingInfo.valueEl.textContent = formatNumber(normalizeFiniteNumber(key.paid_fallback_pending_count) ?? 0);
      paidResetInfo.valueEl.textContent = formatDate(key.usage_reset_at_ms);
      lifetimeSpendInfo.valueEl.textContent =
        usage && Object.prototype.hasOwnProperty.call(usage, "metered_spend_microcredits")
          ? formatMicrocreditsAsCredits(usage.metered_spend_microcredits)
          : "unknown";
      fallbackCountInfo.valueEl.textContent =
        usage && Object.prototype.hasOwnProperty.call(usage, "metered_fallback_requests")
          ? formatNumber(usage.metered_fallback_requests)
          : "unknown";
      meteredWindowCountInfo.valueEl.textContent = meteredUsage ? formatNumber(meteredUsage.request_count) : "unknown";
      surplusWindowCountInfo.valueEl.textContent = surplusUsage ? formatNumber(surplusUsage.request_count) : "unknown";
      meteredWindowSpendInfo.valueEl.textContent = meteredUsage
        ? formatMicrocreditsAsCredits(meteredUsage.spend_microcredits)
        : "unknown";
      surplusWindowSpendInfo.valueEl.textContent = surplusUsage
        ? formatMicrocreditsAsCredits(surplusUsage.spend_microcredits)
        : "unknown";

      if (enabled && limit !== -1 && limit <= 0) {
        paidLimitInfo.item.dataset.state = "bad";
      } else {
        delete paidLimitInfo.item.dataset.state;
      }
      if (reserved > 0) {
        paidReservedInfo.item.dataset.state = "warning";
      } else {
        delete paidReservedInfo.item.dataset.state;
      }
    };
    updatePaidFallbackInfo();

    const status = document.createElement("span");
    status.dataset.badge = "status";
    status.dataset.state = statusKind === "active" ? "ok" : statusKind === "expired" ? "warning" : "bad";
    status.textContent = statusKind === "revoked" ? "Revoked" : statusKind === "expired" ? "Expired" : "Active";
    const actionRow = document.createElement("div");
    actionRow.dataset.keyActions = "actions";
    actionRow.dataset.actionRow = "actions";

    const editBtn = document.createElement("button");
    editBtn.type = "button";
    applyIconButton(editBtn, "edit", "Edit API key");
    actionRow.appendChild(editBtn);

    const renderKeyActions = (statusKind) => {
      actionRow.textContent = "";
      actionRow.appendChild(editBtn);
      if (statusKind !== "revoked") {
        const revokeBtn = document.createElement("button");
        revokeBtn.type = "button";
        revokeBtn.dataset.variant = "danger";
        applyIconButton(revokeBtn, "revoke", "Revoke API key");
        revokeBtn.addEventListener("click", () => {
          void revokeKey(key.id, currentKeyLabel(), revokeBtn);
        });
        actionRow.appendChild(revokeBtn);
        return;
      }

      const restoreBtn = document.createElement("button");
      restoreBtn.type = "button";
      applyIconButton(restoreBtn, "restore", "Unrevoke API key");
      restoreBtn.addEventListener("click", () => {
        void unrevokeKey(key.id, currentKeyLabel(), restoreBtn);
      });
      actionRow.appendChild(restoreBtn);

      const deleteBtn = document.createElement("button");
      deleteBtn.type = "button";
      deleteBtn.dataset.variant = "danger";
      applyIconButton(deleteBtn, "trash", "Delete API key");
      deleteBtn.addEventListener("click", () => {
        void deleteKey(key.id, currentKeyLabel(), deleteBtn);
      });
      actionRow.appendChild(deleteBtn);
    };
    renderKeyActions(statusKind);

    controls.appendChild(status);
    controls.appendChild(actionRow);

    header.appendChild(title);
    header.appendChild(controls);

    main.appendChild(header);
    const primaryInfo = document.createElement("div");
    primaryInfo.dataset.keyInfo = "info";
    primaryInfo.append(usageInfo.item, expiresInfo.item, observedInfo.item);
    const keyDetails = document.createElement("details");
    keyDetails.dataset.disclosure = "";
    const keyDetailsTitle = document.createElement("summary");
    keyDetailsTitle.textContent = "Key details";
    keyDetails.append(keyDetailsTitle, infoRow);
    main.append(primaryInfo, keyDetails);
    main.appendChild(paidFallbackSummary);

    const editPanel = document.createElement("div");
    editPanel.dataset.keyEdit = "panel";
    editPanel.dataset.editPanel = "panel";
    editPanel.hidden = true;

    const editFields = document.createElement("div");
    editFields.dataset.keyEditFields = "fields";
    editFields.dataset.editFields = "fields";

    const nameField = document.createElement("label");
    nameField.dataset.field = "true";
    const nameLabel = document.createElement("span");
    nameLabel.dataset.label = "label";
    nameLabel.textContent = "Name";
    const nameInput = document.createElement("input");
    nameInput.type = "text";
    nameInput.inputMode = "text";
    nameInput.autocomplete = "off";
    nameInput.value = key.name || "";
    nameField.appendChild(nameLabel);
    nameField.appendChild(nameInput);

    const limitField = document.createElement("label");
    limitField.dataset.field = "true";
    const limitLabel = document.createElement("span");
    limitLabel.dataset.label = "label";
    limitLabel.textContent = "Request limit";
    const limitInput = document.createElement("input");
    limitInput.type = "number";
    limitInput.inputMode = "numeric";
    limitInput.min = "0";
    limitInput.step = "1";
    limitInput.id = `key-usage-limit-${key.id}`;
    const initialLimit = typeof key.usage_limit_requests === "number" ? key.usage_limit_requests : -1;
    let lastFiniteLimit = initialLimit >= 0 ? initialLimit : DEFAULT_FINITE_USAGE_LIMIT;
    limitInput.value = String(lastFiniteLimit);
    limitInput.disabled = initialLimit === -1;
    limitField.appendChild(limitLabel);
    limitField.appendChild(limitInput);

    const limitUnlimited = buildUnlimitedToggle(
      `key-usage-limit-unlimited-${key.id}`,
      limitInput.id,
      "Unlimited requests"
    );
    limitUnlimited.input.checked = initialLimit === -1;

    const windowField = document.createElement("label");
    windowField.dataset.field = "true";
    const windowLabel = document.createElement("span");
    windowLabel.dataset.label = "label";
    windowLabel.textContent = "Window (ms)";
    const windowInput = document.createElement("input");
    windowInput.type = "number";
    windowInput.inputMode = "numeric";
    windowInput.value = String(resolveKeyWindowMs());
    windowField.appendChild(windowLabel);
    windowField.appendChild(windowInput);

    const expiresField = document.createElement("label");
    expiresField.dataset.field = "true";
    const expiresLabel = document.createElement("span");
    expiresLabel.dataset.label = "label";
    expiresLabel.textContent = "Expires At";
    const expiresInput = document.createElement("input");
    expiresInput.type = "datetime-local";
    expiresInput.value = key.expires_at_ms === -1 ? "" : toDateTimeLocalValue(key.expires_at_ms);
    expiresInput.disabled = key.expires_at_ms === -1;
    expiresField.appendChild(expiresLabel);
    expiresField.appendChild(expiresInput);

    const neverLabel = document.createElement("label");
    neverLabel.dataset.check = "true";
    const neverInput = document.createElement("input");
    neverInput.type = "checkbox";
    neverInput.checked = key.expires_at_ms === -1;
    const neverText = document.createElement("span");
    neverText.textContent = "Never expires";
    neverLabel.appendChild(neverInput);
    neverLabel.appendChild(neverText);

    const paidFallbackEditor = document.createElement("section");
    paidFallbackEditor.dataset.paidFallbackEditor = "editor";

    const paidFallbackToggle = document.createElement("label");
    paidFallbackToggle.dataset.check = "true";
    paidFallbackToggle.dataset.paidFallbackToggle = "toggle";
    const paidFallbackToggleCopy = document.createElement("span");
    const paidFallbackToggleTitle = document.createElement("strong");
    paidFallbackToggleTitle.textContent = "Metered paid overflow";
    const paidFallbackToggleHint = document.createElement("small");
    paidFallbackToggleHint.textContent = "Fallback after the final Codex 429.";
    paidFallbackToggleCopy.appendChild(paidFallbackToggleTitle);
    paidFallbackToggleCopy.appendChild(paidFallbackToggleHint);
    const paidFallbackInput = document.createElement("input");
    paidFallbackInput.type = "checkbox";
    paidFallbackInput.setAttribute("role", "switch");
    paidFallbackInput.checked = key.paid_fallback_enabled === true;
    paidFallbackToggle.appendChild(paidFallbackToggleCopy);
    paidFallbackToggle.appendChild(paidFallbackInput);

    const paidFallbackSettings = document.createElement("div");
    paidFallbackSettings.dataset.paidFallbackSettings = "settings";
    const paidFallbackLimitField = document.createElement("label");
    paidFallbackLimitField.dataset.field = "true";
    const paidFallbackLimitLabel = document.createElement("span");
    paidFallbackLimitLabel.dataset.label = "label";
    paidFallbackLimitLabel.textContent = "Window cap (credits)";
    const paidFallbackLimitInput = document.createElement("input");
    paidFallbackLimitInput.type = "number";
    paidFallbackLimitInput.inputMode = "decimal";
    paidFallbackLimitInput.min = "0";
    paidFallbackLimitInput.step = "0.000001";
    paidFallbackLimitInput.placeholder = "1";
    paidFallbackLimitInput.id = `key-paid-fallback-limit-${key.id}`;
    const initialPaidFallbackLimit = normalizeFiniteNumber(key.paid_fallback_limit_credits) ?? 0;
    let lastFinitePaidFallbackLimit =
      initialPaidFallbackLimit > 0 ? initialPaidFallbackLimit : DEFAULT_FINITE_PAID_FALLBACK_LIMIT;
    paidFallbackLimitInput.value = String(lastFinitePaidFallbackLimit);
    paidFallbackLimitField.appendChild(paidFallbackLimitLabel);
    paidFallbackLimitField.appendChild(paidFallbackLimitInput);

    const paidLimitUnlimited = buildUnlimitedToggle(
      `key-paid-fallback-limit-unlimited-${key.id}`,
      paidFallbackLimitInput.id,
      "Unlimited credits"
    );
    paidLimitUnlimited.input.checked = initialPaidFallbackLimit === -1;

    const paidFallbackWarning = document.createElement("p");
    paidFallbackWarning.dataset.paidFallbackWarning = "warning";
    paidFallbackWarning.textContent =
      "Enabling fallback can send prompts, code, tools, and attachments to Metered. Pricing is checked when fallback is enabled.";

    const paidFallbackLimitControl = document.createElement("div");
    paidFallbackLimitControl.dataset.limitControl = "true";
    const paidFallbackLimitHelp = document.createElement("small");
    paidFallbackLimitHelp.dataset.fieldHelp = "true";
    paidFallbackLimitHelp.textContent = "Leave unchecked to use the credit cap. Check to remove the window cap.";

    paidFallbackLimitControl.appendChild(paidFallbackLimitField);
    paidFallbackLimitControl.appendChild(paidLimitUnlimited.label);
    paidFallbackLimitControl.appendChild(paidFallbackLimitHelp);
    paidFallbackSettings.appendChild(paidFallbackLimitControl);
    paidFallbackSettings.appendChild(paidFallbackWarning);
    paidFallbackEditor.appendChild(paidFallbackToggle);
    paidFallbackEditor.appendChild(paidFallbackSettings);

    const syncPaidFallbackEditorVisibility = () => {
      const enabled = paidFallbackInput.checked;
      const unlimited = paidLimitUnlimited.input.checked;
      paidFallbackSettings.hidden = !enabled;
      paidFallbackLimitInput.disabled = !enabled || unlimited;
      paidFallbackLimitInput.required = enabled && !unlimited;
    };
    syncPaidFallbackEditorVisibility();

    editFields.appendChild(nameField);
    editFields.appendChild(limitField);
    editFields.appendChild(limitUnlimited.label);
    editFields.appendChild(windowField);
    editFields.appendChild(expiresField);
    editPanel.appendChild(editFields);

    const presetRow = document.createElement("div");
    presetRow.dataset.layout = "row";
    const preset1m = document.createElement("button");
    preset1m.type = "button";
    preset1m.textContent = "1m";
    const preset1h = document.createElement("button");
    preset1h.type = "button";
    preset1h.textContent = "1h";
    const preset1d = document.createElement("button");
    preset1d.type = "button";
    preset1d.textContent = "1d";
    const preset1w = document.createElement("button");
    preset1w.type = "button";
    preset1w.textContent = "1w";
    presetRow.appendChild(preset1m);
    presetRow.appendChild(preset1h);
    presetRow.appendChild(preset1d);
    presetRow.appendChild(preset1w);

    editPanel.appendChild(presetRow);
    editPanel.appendChild(neverLabel);
    editPanel.appendChild(paidFallbackEditor);

    const editBadge = document.createElement("span");
    editBadge.dataset.badge = "status";
    editBadge.dataset.state = "unknown";
    editBadge.textContent = "Idle";

    editPanel.appendChild(editBadge);

    const setEditBadge = (state, text) => setBadge(editBadge, state, text);

    let editSaving = false;
    let editQueued = false;
    let editDirty = false;
    const editorTarget = apiUrl("/admin/api-keys");
    const editorToken = getAdminToken();
    let editSnapshot = {
      name: key.name || "",
      usage_limit_requests: typeof key.usage_limit_requests === "number" ? key.usage_limit_requests : -1,
      window_ms: resolveKeyWindowMs(),
      expires_at_ms: typeof key.expires_at_ms === "number" ? key.expires_at_ms : -1,
      paid_fallback_enabled: key.paid_fallback_enabled === true,
      paid_fallback_limit_credits: normalizeFiniteNumber(key.paid_fallback_limit_credits) ?? 0,
    };

    const getEditInputState = () => ({
      name: nameInput.value,
      limit: limitInput.value,
      limitUnlimited: limitUnlimited.input.checked,
      window: windowInput.value,
      expires: expiresInput.value,
      never: neverInput.checked,
      paidFallbackEnabled: paidFallbackInput.checked,
      paidFallbackLimit: paidFallbackLimitInput.value,
      paidFallbackLimitUnlimited: paidLimitUnlimited.input.checked,
    });

    const isSameEditInputState = (left, right) =>
      left.name === right.name &&
      left.limit === right.limit &&
      left.limitUnlimited === right.limitUnlimited &&
      left.window === right.window &&
      left.expires === right.expires &&
      left.never === right.never &&
      left.paidFallbackEnabled === right.paidFallbackEnabled &&
      left.paidFallbackLimit === right.paidFallbackLimit &&
      left.paidFallbackLimitUnlimited === right.paidFallbackLimitUnlimited;

    const syncEditInputsFromKey = () => {
      nameInput.value = key.name || "";
      const limit = typeof key.usage_limit_requests === "number" ? key.usage_limit_requests : -1;
      limitUnlimited.input.checked = limit === -1;
      if (limit >= 0) lastFiniteLimit = limit;
      limitInput.value = String(lastFiniteLimit);
      limitInput.disabled = limitUnlimited.input.checked;
      windowInput.value = String(resolveKeyWindowMs());
      neverInput.checked = key.expires_at_ms === -1;
      expiresInput.disabled = neverInput.checked;
      expiresInput.value = neverInput.checked ? "" : toDateTimeLocalValue(key.expires_at_ms);
      paidFallbackInput.checked = key.paid_fallback_enabled === true;
      const paidLimit = normalizeFiniteNumber(key.paid_fallback_limit_credits) ?? 0;
      paidLimitUnlimited.input.checked = paidLimit === -1;
      if (paidLimit > 0) lastFinitePaidFallbackLimit = paidLimit;
      paidFallbackLimitInput.value = String(lastFinitePaidFallbackLimit);
      syncPaidFallbackEditorVisibility();
    };

    const updateUsageInfo = () => {
      const usageData = getUsageInfoData();
      limitInfo.valueEl.textContent = formatLimitValue(usageData.limitValue);
      if (usageData.limitValue === 0) {
        limitInfo.item.dataset.state = "bad";
      } else {
        delete limitInfo.item.dataset.state;
      }
      windowInfo.valueEl.textContent = formatWindowShort(usageData.windowMs);
      windowInfo.valueEl.title = formatWindowMs(usageData.windowMs);
      usageInfo.valueEl.textContent = usageData.usageText;
      if (usageData.state) {
        usageInfo.item.dataset.state = usageData.state;
      } else {
        delete usageInfo.item.dataset.state;
      }
      usageInfo.valueEl.title = usageData.title;
      resetInfo.valueEl.textContent = formatDate(key.usage_reset_at_ms);
      observedInfo.valueEl.textContent = formatDate(observedAtMs);
      updatePaidFallbackInfo();
    };

    const updateKeyStatus = () => {
      const nextStatusKind = getApiKeyStatus(key);
      row.dataset.state = nextStatusKind;
      status.dataset.state = nextStatusKind === "active" ? "ok" : nextStatusKind === "expired" ? "warning" : "bad";
      status.textContent =
        nextStatusKind === "revoked" ? "Revoked" : nextStatusKind === "expired" ? "Expired" : "Active";
      if (nextStatusKind !== statusKind) renderKeyActions(nextStatusKind);
      statusKind = nextStatusKind;
      expiresInfo.valueEl.textContent = formatExpires(key.expires_at_ms);
      if (nextStatusKind === "expired") expiresInfo.item.dataset.state = "bad";
      else delete expiresInfo.item.dataset.state;
      row.hidden = view !== "all" && view !== nextStatusKind;
    };
    statusRefreshers.push(updateKeyStatus);

    const buildEditPayload = () => {
      const payload = { id: key.id };
      let changed = false;

      const nextName = nameInput.value.trim();
      if (!nextName) {
        setEditBadge("bad", "Name required");
        return null;
      }
      if (nextName !== editSnapshot.name) {
        payload.name = nextName;
        changed = true;
      }

      let nextLimit;
      if (limitUnlimited.input.checked) {
        nextLimit = -1;
      } else {
        const parsed = parseFiniteUsageLimit(limitInput.value);
        if (parsed === null) {
          setEditBadge("bad", "Rate limit must be a non-negative number");
          return null;
        }
        nextLimit = parsed;
      }
      if (nextLimit !== editSnapshot.usage_limit_requests) {
        payload.usage_limit_requests = nextLimit;
        changed = true;
      }

      const windowResult = parseKernelWindowValue(windowInput.value, setEditBadge);
      if (!windowResult.ok) return null;
      let nextWindowMs = editSnapshot.window_ms;
      if (windowResult.value !== null) {
        nextWindowMs = windowResult.value;
      } else {
        windowInput.value = String(editSnapshot.window_ms);
      }
      if (nextWindowMs !== editSnapshot.window_ms) {
        payload.window_ms = nextWindowMs;
        changed = true;
      }

      let nextExpiresAtMs;
      if (neverInput.checked) {
        nextExpiresAtMs = -1;
      } else {
        const parsed = parseDateTimeLocalValue(expiresInput.value);
        if (parsed === null) {
          setEditBadge("bad", "Expiration required");
          return null;
        }
        nextExpiresAtMs = parsed;
      }
      if (nextExpiresAtMs !== editSnapshot.expires_at_ms) {
        payload.expires_at_ms = nextExpiresAtMs;
        changed = true;
      }

      const nextPaidFallbackEnabled = paidFallbackInput.checked;
      let nextPaidFallbackLimit = editSnapshot.paid_fallback_limit_credits;
      if (nextPaidFallbackEnabled) {
        if (paidLimitUnlimited.input.checked) {
          nextPaidFallbackLimit = -1;
        } else {
          const parsed = parseFinitePaidFallbackLimit(paidFallbackLimitInput.value);
          if (parsed === null) {
            setEditBadge("bad", "Fallback cap must be a positive number or Unlimited");
            return null;
          }
          nextPaidFallbackLimit = parsed;
        }
      }
      if (nextPaidFallbackEnabled && nextPaidFallbackLimit !== -1 && nextPaidFallbackLimit <= 0) {
        setEditBadge("bad", "Fallback cap must be positive or Unlimited");
        return null;
      }
      if (nextPaidFallbackEnabled !== editSnapshot.paid_fallback_enabled) {
        payload.paid_fallback_enabled = nextPaidFallbackEnabled;
        changed = true;
      }
      if (nextPaidFallbackLimit !== editSnapshot.paid_fallback_limit_credits) {
        payload.paid_fallback_limit_credits = nextPaidFallbackLimit;
        changed = true;
      }

      if (!changed) {
        editDirty = false;
        setEditBadge("ok", "Saved");
        return null;
      }

      return {
        payload,
        nextSnapshot: {
          name: nextName,
          usage_limit_requests: nextLimit,
          window_ms: nextWindowMs,
          expires_at_ms: nextExpiresAtMs,
          paid_fallback_enabled: nextPaidFallbackEnabled,
          paid_fallback_limit_credits: nextPaidFallbackLimit,
        },
      };
    };

    const saveEdits = async () => {
      if (!editDirty || editSaving) return;
      if (!editPanel.isConnected || editorTarget !== apiUrl("/admin/api-keys") || editorToken !== getAdminToken()) {
        setEditBadge("bad", "Target changed; reload this key");
        return;
      }
      const result = buildEditPayload();
      if (!result) return;
      const token = getAdminToken();
      if (!token && !hasAdminCredential()) {
        setEditBadge("bad", "Missing token");
        setAuthBadge("bad", "Missing token");
        tokenInput.focus();
        return;
      }
      const { payload, nextSnapshot } = result;
      const hasExpiresField = Object.prototype.hasOwnProperty.call(payload, "expires_at_ms");
      const requestInputs = getEditInputState();
      const initializingPaidFallback =
        payload.paid_fallback_enabled === true && editSnapshot.paid_fallback_enabled === false;
      editSaving = true;
      const requestTarget = apiUrl("/admin/api-keys");
      setEditBadge("unknown", initializingPaidFallback ? "Initializing Metered..." : "Saving...");
      try {
        const res = await fetch(requestTarget, {
          method: "PATCH",
          headers: {
            "Content-Type": "application/json",
            Authorization: `Bearer ${token}`,
          },
          body: JSON.stringify(payload),
        });
        const data = await res.json().catch(() => null);
        if (requestTarget !== apiUrl("/admin/api-keys") || token !== getAdminToken() || !editPanel.isConnected) return;
        if (!res.ok) {
          setEditBadge("bad", data?.error?.message ?? "Error");
          return;
        }

        const updatedName = typeof data?.name === "string" ? data.name : nextSnapshot.name;
        const updatedLimit =
          typeof data?.usage_limit_requests === "number"
            ? data.usage_limit_requests
            : nextSnapshot.usage_limit_requests;
        const updatedWindowMs = typeof data?.window_ms === "number" ? data.window_ms : nextSnapshot.window_ms;
        const updatedExpires =
          typeof data?.expires_at_ms === "number" ? data.expires_at_ms : nextSnapshot.expires_at_ms;
        const updatedPaidFallbackEnabled =
          typeof data?.paid_fallback_enabled === "boolean"
            ? data.paid_fallback_enabled
            : nextSnapshot.paid_fallback_enabled;
        const updatedPaidFallbackLimit =
          typeof data?.paid_fallback_limit_credits === "number"
            ? data.paid_fallback_limit_credits
            : nextSnapshot.paid_fallback_limit_credits;
        const expiresMismatch =
          hasExpiresField &&
          typeof data?.expires_at_ms === "number" &&
          data.expires_at_ms !== nextSnapshot.expires_at_ms;
        const resolvedExpires = expiresMismatch ? nextSnapshot.expires_at_ms : updatedExpires;

        key.name = updatedName;
        key.usage_limit_requests = updatedLimit;
        key.window_ms = updatedWindowMs;
        key.expires_at_ms = resolvedExpires;
        key.paid_fallback_enabled = updatedPaidFallbackEnabled;
        key.paid_fallback_limit_credits = updatedPaidFallbackLimit;
        if (typeof data?.usage_requests === "number") key.usage_requests = data.usage_requests;
        if (typeof data?.usage_reset_at_ms === "number") key.usage_reset_at_ms = data.usage_reset_at_ms;
        if (typeof data?.paid_fallback_spent_credits === "number") {
          key.paid_fallback_spent_credits = data.paid_fallback_spent_credits;
        }
        if (typeof data?.paid_fallback_reserved_credits === "number") {
          key.paid_fallback_reserved_credits = data.paid_fallback_reserved_credits;
        }

        title.textContent = key.name || "Untitled";
        updateKeyStatus();
        observedAtMs = Date.now();
        updateUsageInfo();

        const inputsUnchanged = isSameEditInputState(requestInputs, getEditInputState());
        if (inputsUnchanged && !expiresMismatch) {
          syncEditInputsFromKey();
        }

        editSnapshot = {
          name: key.name || "",
          usage_limit_requests: key.usage_limit_requests,
          window_ms: resolveKeyWindowMs(),
          expires_at_ms: key.expires_at_ms,
          paid_fallback_enabled: key.paid_fallback_enabled === true,
          paid_fallback_limit_credits: normalizeFiniteNumber(key.paid_fallback_limit_credits) ?? 0,
        };
        editDirty = expiresMismatch || !inputsUnchanged;
        if (expiresMismatch) {
          setEditBadge("bad", "Save conflict — retry");
        } else if (editDirty) {
          setEditBadge("unknown", "Editing...");
        } else {
          setEditBadge("ok", "Saved");
        }
        refreshKeyRows();
      } catch {
        setEditBadge("bad", "Offline");
      } finally {
        editSaving = false;
        if (editQueued) {
          editQueued = false;
          scheduleEditSave();
        }
      }
    };

    const scheduleEditSave = debounce(() => {
      void saveEdits();
    }, 1000);

    const markEditDirty = () => {
      editDirty = true;
      if (editSaving) {
        editQueued = true;
        return;
      }
      scheduleEditSave();
    };

    editBtn.addEventListener("click", () => {
      const willOpen = editPanel.hidden;
      editPanel.hidden = !willOpen;
      applyIconButton(editBtn, willOpen ? "close" : "edit", willOpen ? "Close editor" : "Edit API key");
    });

    nameInput.addEventListener("input", () => {
      markEditDirty();
    });
    limitInput.addEventListener("input", () => {
      if (!limitUnlimited.input.checked) {
        const current = Number(limitInput.value);
        if (Number.isFinite(current) && current >= 0) lastFiniteLimit = Math.trunc(current);
      }
      markEditDirty();
    });
    limitUnlimited.input.addEventListener("change", () => {
      if (limitUnlimited.input.checked) {
        const current = Number(limitInput.value);
        if (Number.isFinite(current) && current >= 0) lastFiniteLimit = Math.trunc(current);
      }
      limitInput.value = String(lastFiniteLimit);
      limitInput.disabled = limitUnlimited.input.checked;
      markEditDirty();
    });
    windowInput.addEventListener("input", () => {
      markEditDirty();
    });
    expiresInput.addEventListener("input", () => {
      markEditDirty();
    });
    neverInput.addEventListener("change", () => {
      expiresInput.disabled = neverInput.checked;
      if (neverInput.checked) expiresInput.value = "";
      markEditDirty();
    });
    paidFallbackInput.addEventListener("change", () => {
      syncPaidFallbackEditorVisibility();
      markEditDirty();
      const paidFallbackLimit = Number(paidFallbackLimitInput.value);
      if (paidFallbackInput.checked && !paidLimitUnlimited.input.checked && !(paidFallbackLimit > 0)) {
        paidFallbackLimitInput.focus();
      }
    });
    paidFallbackLimitInput.addEventListener("input", () => {
      if (!paidLimitUnlimited.input.checked) {
        const current = Number(paidFallbackLimitInput.value);
        if (Number.isFinite(current) && current > 0) lastFinitePaidFallbackLimit = current;
      }
      markEditDirty();
    });
    paidLimitUnlimited.input.addEventListener("change", () => {
      if (paidLimitUnlimited.input.checked) {
        const current = Number(paidFallbackLimitInput.value);
        if (Number.isFinite(current) && current > 0) lastFinitePaidFallbackLimit = current;
      }
      paidFallbackLimitInput.value = String(lastFinitePaidFallbackLimit);
      syncPaidFallbackEditorVisibility();
      markEditDirty();
    });

    preset1m.addEventListener("click", () => {
      windowInput.value = "60000";
      markEditDirty();
    });
    preset1h.addEventListener("click", () => {
      windowInput.value = "3600000";
      markEditDirty();
    });
    preset1d.addEventListener("click", () => {
      windowInput.value = "86400000";
      markEditDirty();
    });
    preset1w.addEventListener("click", () => {
      windowInput.value = "604800000";
      markEditDirty();
    });

    main.appendChild(editPanel);

    if (key?.id) {
      const { panel } = buildApiKeyRequestLogsPanel(key.id);
      panel.addEventListener("toggle", () => {
        if (panel.open) {
          void hydrateApiKeyRequestLogs(panel, key.id);
        }
      });
      main.appendChild(panel);
    }

    const hasUsageField = Object.prototype.hasOwnProperty.call(key, "usage");
    const usage = hasUsageField ? key.usage : undefined;

    if (hasUsageField) {
      main.appendChild(
        buildUsageDetails(usage, {
          label: "Request limit",
          unavailable: "Request count unavailable.",
          empty: "No request count available.",
        })
      );
    }

    row.appendChild(main);
    keysList.appendChild(row);
  });
  refreshKeyRows = () => {
    statusRefreshers.forEach((refresh) => refresh());
    const visibleCount = view === "all" ? keys.length : keys.filter((key) => getApiKeyStatus(key) === view).length;
    if (visibleCount) {
      emptyMessage?.remove();
      emptyMessage = null;
      setKeysBadge("ok", `${formatPlural(visibleCount, "API key")}`);
    } else {
      if (!emptyMessage) {
        emptyMessage = document.createElement("p");
        emptyMessage.dataset.empty = "keys";
        emptyMessage.textContent = view === "all" ? "No API keys yet." : `No ${view} API keys.`;
        keysList.appendChild(emptyMessage);
      }
      setKeysBadge("ok", view === "all" ? "No API keys" : `No ${view} API keys`);
    }
    updateAccessApiKeysSummary();
    scheduleKeyExpiryRefresh();
  };
  refreshKeyRows();
};

const renderPasskeyUsers = (users) => {
  passkeyUsersList.textContent = "";
  if (!Array.isArray(users) || users.length === 0) {
    setPasskeyUsersMessage("No passkey users yet.");
    setPasskeyUsersBadge("ok", "No users");
    return;
  }

  users.forEach((user, index) => {
    const row = document.createElement("div");
    row.dataset.key = "passkey-user";
    row.dataset.state = user.is_admin ? "active" : "warning";
    row.style.setProperty("--i", index);
    row.setAttribute("role", "listitem");

    const main = document.createElement("div");
    main.dataset.keyMain = "main";

    const header = document.createElement("header");
    header.dataset.keyHeader = "header";

    const title = document.createElement("h3");
    title.dataset.keyTitle = "title";
    title.textContent = typeof user.handle === "string" && user.handle ? user.handle : "Unknown username";

    const controls = document.createElement("div");
    controls.dataset.keyControls = "controls";

    const status = document.createElement("span");
    status.dataset.badge = "role";
    status.dataset.state = user.is_admin ? "ok" : "unknown";
    status.textContent = user.is_admin ? "Admin" : "User";

    const adminLabel = document.createElement("label");
    adminLabel.dataset.check = "admin";
    const adminCheckbox = document.createElement("input");
    adminCheckbox.type = "checkbox";
    adminCheckbox.checked = user.is_admin === true;
    adminCheckbox.dataset.passkeyUserAdmin = user.id;
    const adminText = document.createElement("span");
    adminText.textContent = "Admin";
    adminLabel.appendChild(adminCheckbox);
    adminLabel.appendChild(adminText);

    adminCheckbox.addEventListener("change", () => {
      void updatePasskeyUserAdmin(user.id, adminCheckbox.checked, adminCheckbox);
    });

    controls.appendChild(status);
    controls.appendChild(adminLabel);
    header.appendChild(title);
    header.appendChild(controls);

    const infoRow = document.createElement("div");
    infoRow.dataset.keyInfo = "info";
    appendKeyInfo(infoRow, "Passkeys", formatNumber(user.credential_count ?? 0));
    appendKeyInfo(infoRow, "Updated", formatDate(user.updated_at_ms));
    const userDetails = document.createElement("details");
    userDetails.dataset.disclosure = "";
    const userDetailsTitle = document.createElement("summary");
    userDetailsTitle.textContent = "Account details";
    const userFacts = document.createElement("div");
    userFacts.dataset.keyInfo = "info";
    appendKeyInfo(userFacts, "User ID", user.id ?? "unknown", { mono: true });
    appendKeyInfo(userFacts, "Created", formatDate(user.created_at_ms));
    userDetails.append(userDetailsTitle, userFacts);

    main.appendChild(header);
    main.appendChild(infoRow);
    main.appendChild(userDetails);
    row.appendChild(main);
    passkeyUsersList.appendChild(row);
  });

  setPasskeyUsersBadge("ok", formatPlural(users.length, "user"));
};

const refreshPasskeyUsers = async () => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setPasskeyUsersBadge("bad", "Missing token");
    setPasskeyUsersMessage("Sign in with Passport to manage passkey users.");
    return;
  }

  if (passkeyUsersLoading) return;
  passkeyUsersLoading = true;
  setPasskeyUsersBadge("unknown", passkeyUsersLoadedAt ? "Cached · refreshing" : "Loading...");

  try {
    const res = await fetch(apiUrl("/admin/passkey-users"), {
      headers: { Authorization: `Bearer ${token}` },
      cache: "no-store",
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      if (passkeyUsersLoadedAt) {
        setPasskeyUsersBadge("unknown", "Cached · refresh unavailable");
        return;
      }
      setPasskeyUsersBadge("bad", data?.error?.message ?? "Error");
      setPasskeyUsersMessage(
        res.status === 403
          ? "Administrator access required. Sign in with Passport again."
          : "Failed to load passkey users."
      );
      return;
    }

    passkeyUsers = Array.isArray(data?.data) ? data.data : [];
    passkeyUsersLoadedAt = Date.now();
    renderPasskeyUsers(passkeyUsers);
  } catch {
    if (passkeyUsersLoadedAt) {
      setPasskeyUsersBadge("unknown", "Cached · offline");
      return;
    }
    passkeyUsers = [];
    setPasskeyUsersBadge("bad", "Offline");
    setPasskeyUsersMessage("Failed to load passkey users.");
  } finally {
    passkeyUsersLoading = false;
  }
};

const ensurePasskeyUsersLoaded = async () => {
  if (currentAdminView !== "users") return;
  if (passkeyUsersLoading) return;
  if (passkeyUsersLoadedAt && Date.now() - passkeyUsersLoadedAt < 10_000) {
    renderPasskeyUsers(passkeyUsers);
    return;
  }
  await refreshPasskeyUsers();
};

const updatePasskeyUserAdmin = async (id, isAdmin, checkbox) => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setPasskeyUsersBadge("bad", "Missing token");
    checkbox.checked = !isAdmin;
    tokenInput.focus();
    return;
  }

  checkbox.disabled = true;
  setPasskeyUsersBadge("unknown", "Saving...");
  try {
    const res = await fetch(apiUrl("/admin/passkey-users"), {
      method: "PATCH",
      headers: {
        "Content-Type": "application/json",
        Authorization: `Bearer ${token}`,
      },
      body: JSON.stringify({ id, is_admin: isAdmin }),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      checkbox.checked = !isAdmin;
      setPasskeyUsersBadge("bad", data?.error?.message ?? "Error");
      return;
    }
    const updated = data?.user;
    passkeyUsers = passkeyUsers.map((user) => (user.id === id && updated ? updated : user));
    renderPasskeyUsers(passkeyUsers);
    setPasskeyUsersBadge("ok", "Saved");
  } catch {
    checkbox.checked = !isAdmin;
    setPasskeyUsersBadge("bad", "Offline");
  } finally {
    checkbox.disabled = false;
  }
};

const ADMIN_VIEW_DEFAULT = "loading";
const ADMIN_VIEW_AUTHENTICATED_DEFAULT = "analytics";
const VIEW_HASHES = {
  loading: "loading",
  keys: "keys",
  users: "users",
  kernel: "kernel",
  pubkeys: "pubkeys",
  defaults: "defaults",
  models: "models",
  analytics: "analytics",
  providers: "providers",
  errors: "errors",
  supervisor: "supervisor",
};
const VIEW_REQUIREMENTS = {
  keys: "admin",
  users: "admin",
  kernel: "admin",
  pubkeys: "admin",
  defaults: "admin",
  models: "admin",
  analytics: "admin",
  providers: "admin",
  errors: "admin",
  supervisor: "admin",
};
const VIEW_HASH_ALIASES = new Map([
  ["loading", "loading"],
  ["view-loading", "loading"],
  ["api-keys", "keys"],
  ["keys", "keys"],
  ["view-keys", "keys"],
  ["users", "users"],
  ["view-users", "users"],
  ["github-access", "kernel"],
  ["kernel", "kernel"],
  ["view-kernel", "kernel"],
  ["kernel-attestation", "pubkeys"],
  ["pubkeys", "pubkeys"],
  ["view-pubkeys", "pubkeys"],
  ["defaults", "defaults"],
  ["view-defaults", "defaults"],
  ["analytics", "analytics"],
  ["view-analytics", "analytics"],
  ["provider-analytics", "analytics"],
  ["providers", "providers"],
  ["view-providers", "providers"],
  ["provider-selection", "providers"],
  ["view-provider-selection", "providers"],
  ["models", "models"],
  ["view-models", "models"],
  ["errors", "errors"],
  ["view-errors", "errors"],
  ["supervisor", "supervisor"],
  ["view-supervisor", "supervisor"],
  ["auth", "session"],
  ["session", "session"],
  ["view-session", "session"],
]);

const normalizeAdminView = (view) => (viewSections[view] ? view : ADMIN_VIEW_DEFAULT);

const canAccessView = (view) => {
  if (view === "loading") return true;
  return VIEW_REQUIREMENTS[view] === "admin" && adminAccessState.isAdmin === true;
};

const setTabState = (tab, selected, enabled = true) => {
  tab.setAttribute("aria-selected", selected ? "true" : "false");
  tab.setAttribute("aria-disabled", enabled ? "false" : "true");
  tab.disabled = !enabled;
  tab.tabIndex = enabled && selected ? 0 : -1;
  if (!enabled) {
    tab.title = "Admin sign-in required";
  } else {
    tab.removeAttribute("title");
  }
};

const revealTabInList = (tab) => {
  const tablist = tab?.closest('[role="tablist"]');
  if (!tablist) return;
  globalThis.requestAnimationFrame(() => {
    const targetLeft = tab.offsetLeft - (tablist.clientWidth - tab.offsetWidth) / 2;
    tablist.scrollTo({
      left: Math.max(0, targetLeft),
      behavior: "auto",
    });
  });
};

const bindTablistKeyboard = (tablist) => {
  if (!tablist) return;
  tablist.addEventListener("keydown", (event) => {
    if (!["ArrowLeft", "ArrowRight", "Home", "End"].includes(event.key)) return;
    const tabs = [...tablist.querySelectorAll('[role="tab"]:not(:disabled)')];
    if (!tabs.length) return;
    const currentIndex = Math.max(0, tabs.indexOf(document.activeElement));
    const nextIndex =
      event.key === "Home"
        ? 0
        : event.key === "End"
          ? tabs.length - 1
          : event.key === "ArrowRight"
            ? (currentIndex + 1) % tabs.length
            : (currentIndex - 1 + tabs.length) % tabs.length;
    event.preventDefault();
    tabs[nextIndex].focus();
    tabs[nextIndex].click();
  });
};

const viewTabs = {
  analytics: viewTabAnalytics,
  providers: viewTabProviders,
  keys: viewTabKeys,
  users: viewTabUsers,
  kernel: viewTabKernel,
  pubkeys: viewTabPubkeys,
  models: viewTabModels,
  defaults: viewTabDefaults,
  errors: viewTabErrors,
  supervisor: viewTabSupervisor,
};

const viewSections = {
  loading: viewLoading,
  keys: viewKeys,
  users: viewUsers,
  kernel: viewKernel,
  pubkeys: viewPubkeys,
  models: viewModels,
  defaults: viewDefaults,
  analytics: viewAnalytics,
  providers: viewProviders,
  errors: viewErrors,
  supervisor: viewSupervisor,
};

const supervisorView = createSupervisorView({
  section: viewSupervisor,
  getToken: getAdminToken,
  apiUrl,
});

const setErrorsMessage = (message) => {
  errorsList.textContent = "";
  const element = document.createElement("p");
  element.dataset.empty = "errors";
  element.textContent = message;
  errorsList.appendChild(element);
};

const formatRetentionBytes = (bytes) => {
  if (typeof bytes !== "number" || !Number.isFinite(bytes) || bytes < 0) return "unknown";
  const gib = bytes / 1024 ** 3;
  if (gib >= 1) return `${Math.round(gib * 100) / 100} GiB`;
  const mib = bytes / 1024 ** 2;
  if (mib >= 1) return `${Math.round(mib)} MiB`;
  return `${formatNumber(Math.round(bytes / 1024))} KiB`;
};

/**
 * Plain, persistent capture-retention status. Two scopes are labelled separately:
 * the capture-owned KV payload budget, and host text logs which are only sized.
 * The log scope renders independently, so a capture-accounting failure never
 * hides a text-log warning.
 */
const retentionSkipReasonText = (reason) => {
  if (reason === "storage_full") return "not enough space after removing the oldest recordings";
  if (reason === "storage_accounting_in_progress") return "storage accounting is still catching up";
  return "storage is temporarily unavailable";
};

const renderErrorsRetention = (payload) => {
  const parts = [];
  const retention = payload?.retention;
  if (
    retention?.state === "ok" &&
    retention.accounting_complete === true &&
    !retention.accounting_error &&
    [retention.stored_bytes, retention.reserved_bytes, retention.budget_bytes, retention.records].every(
      (value) => typeof value === "number" && Number.isFinite(value) && value >= 0
    ) &&
    Number.isFinite(retention.stored_bytes + retention.reserved_bytes)
  ) {
    const used = retention.stored_bytes + retention.reserved_bytes;
    parts.push(
      `Capture storage ${formatRetentionBytes(used)} of ${formatRetentionBytes(retention.budget_bytes)} · ${formatNumber(
        retention.records
      )} recordings`
    );
    if (typeof retention.evicted_records === "number" && retention.evicted_records > 0) {
      parts.push("Oldest recordings were removed to keep new ones within the 1 GiB limit");
    } else if (retention.near_capacity) {
      parts.push("Approaching the storage limit");
    }
    if (typeof retention.skipped_reason === "string" && retention.skipped_reason) {
      parts.push(`Newest recording skipped: ${retentionSkipReasonText(retention.skipped_reason)}`);
    }
  } else {
    parts.push("Capture storage usage unavailable");
  }
  const logs = payload?.log_files;
  if (logs) {
    if (typeof logs.total_bytes === "number") {
      parts.push(`Gateway text logs ${formatRetentionBytes(logs.total_bytes)}`);
    } else if (Array.isArray(logs.files) && logs.files.length === 0) {
      parts.push("Gateway text-log sizing not applicable on this host (journald logs are separate)");
    } else {
      parts.push("Gateway text log sizes unavailable");
    }
    if (logs.warning) parts.push("Text logs reached 1 GiB; rotation is separate");
  }
  errorsRetention.textContent = `${parts.join(" · ")}.`;
};

const invalidateAdminErrors = (message) => {
  errorsLoadId += 1;
  errorsLoading = false;
  errorsLoadedAt = 0;
  setBadge(errorsBadge, "unknown", "Not loaded");
  errorsUpdated.textContent = "";
  errorsRetention.textContent = "Capture storage status unavailable.";
  setErrorsMessage(message);
};

const renderAdminErrors = (records) => {
  errorsList.textContent = "";
  if (!records.length) {
    setErrorsMessage("No errors recorded in the last seven days.");
    return;
  }
  records.forEach((record) => {
    const row = document.createElement("div");
    row.dataset.key = "gateway-error";
    row.setAttribute("role", "listitem");
    const header = document.createElement("header");
    const title = document.createElement("strong");
    title.textContent = record.failure_kind || `HTTP ${record.status}`;
    const timestamp = document.createElement("span");
    timestamp.dataset.muted = "";
    timestamp.textContent = formatDate(record.created_at_ms);
    header.append(title, timestamp);
    const details = document.createElement("div");
    details.dataset.meta = "usage";
    appendMetaItem(details, "Status", String(record.status), { state: "bad" });
    appendMetaItem(details, "Route", record.route || "unknown");
    appendMetaItem(details, "Provider", record.provider || "gateway");
    appendMetaItem(details, "Model", record.model || "—");
    const diagnostics = document.createElement("details");
    diagnostics.dataset.disclosure = "";
    const summary = document.createElement("summary");
    summary.textContent = "Request details";
    const facts = document.createElement("div");
    facts.dataset.meta = "usage";
    appendMetaItem(facts, "Terminal", record.terminal_type || "error");
    appendMetaItem(facts, "Request", record.request_id || "—", { mono: true });
    appendMetaItem(facts, "Revision", record.deno_revision || "—", { mono: true });
    diagnostics.append(summary, facts);
    row.append(header, details, diagnostics);
    errorsList.appendChild(row);
  });
};

const loadAdminErrors = async () => {
  if (errorsLoading) return;
  const loadId = ++errorsLoadId;
  errorsLoading = true;
  setBadge(errorsBadge, "unknown", errorsLoadedAt ? "Cached · refreshing" : "Loading");
  try {
    const token = getAdminToken();
    const res = await fetch(apiUrl("/admin/errors?limit=200"), {
      headers: token ? { Authorization: `Bearer ${token}` } : {},
      cache: "no-store",
    });
    const data = await res.json().catch(() => null);
    if (loadId !== errorsLoadId) return;
    if (!res.ok) throw new Error(data?.error?.message || "Error history is unavailable");
    const records = Array.isArray(data?.data) ? data.data : [];
    renderAdminErrors(records);
    renderErrorsRetention(data);
    errorsLoadedAt = Date.now();
    setBadge(errorsBadge, records.length ? "bad" : "ok", formatPlural(records.length, "error"));
    errorsUpdated.textContent = `Updated ${formatDate(errorsLoadedAt)}`;
  } catch (error) {
    if (loadId !== errorsLoadId) return;
    if (errorsLoadedAt) {
      setBadge(errorsBadge, "unknown", "Cached · refresh unavailable");
      return;
    }
    setBadge(errorsBadge, "bad", "Unavailable");
    setErrorsMessage(error?.message || "Error history is unavailable");
  } finally {
    if (loadId === errorsLoadId) errorsLoading = false;
  }
};

const getHashView = () => {
  const raw = globalThis.location.hash.replace(/^#/, "").trim().toLowerCase();
  if (!raw) return null;
  return VIEW_HASH_ALIASES.get(raw) ?? null;
};

const syncAdminHash = (view, mode) => {
  if (!mode) return;
  const hash = VIEW_HASHES[view];
  if (!hash) return;
  const nextUrl = `${globalThis.location.pathname}${globalThis.location.search}#${hash}`;
  const current = `${globalThis.location.pathname}${globalThis.location.search}${globalThis.location.hash}`;
  if (current === nextUrl) return;
  const fn = mode === "push" ? "pushState" : "replaceState";
  globalThis.history[fn](null, "", nextUrl);
};

const getAdminPrefetchSignature = () => `${resolveBaseUrl()}::${getAdminToken()}`;

const resetAdminPrefetchState = (summary = "Sign in to prepare the admin views.") => {
  adminPrefetchRunId += 1;
  adminPrefetchSignature = "";
  adminPrefetchPromise = null;
  setLoadingSummary(summary);
  updateLoadingAuthStatus();
  resetLoadingPrefetchStatuses();
};

const runAdminPrefetchTask = async (runId, task) => {
  if (typeof task.allowed === "function" && !task.allowed()) {
    setLoadingStatus(task.key, "unknown", task.skippedText ?? "Skipped");
    return "skipped";
  }
  setLoadingStatus(task.key, "unknown", "Loading");
  try {
    await task.load();
  } catch {
    // The loaders normally own their error UI. This keeps prefetch progress isolated.
  }
  if (runId !== adminPrefetchRunId) return "stale";
  if (task.ready()) {
    setLoadingStatus(task.key, "ok", "Ready");
    return "ready";
  }
  setLoadingStatus(task.key, "bad", "Unavailable");
  return "failed";
};

const startAdminPrefetch = () => {
  if (!adminAccessState.isAdmin) {
    return Promise.resolve({ ready: 0, failed: 0, skipped: 0 });
  }

  const signature = getAdminPrefetchSignature();
  if (adminPrefetchSignature === signature && adminPrefetchPromise) return adminPrefetchPromise;

  const runId = ++adminPrefetchRunId;
  adminPrefetchSignature = signature;
  setLoadingSummary("Preparing admin views...");
  updateLoadingAuthStatus();
  resetLoadingPrefetchStatuses("Queued");

  const tasks = [
    {
      key: "keys",
      load: refreshKeys,
      ready: () => keysLoadedAt > 0,
    },
    {
      key: "users",
      allowed: () => adminAccessState.isAdmin === true,
      skippedText: "Admin sign-in required",
      load: refreshPasskeyUsers,
      ready: () => passkeyUsersLoadedAt > 0,
    },
    {
      key: "kernel",
      load: loadKernelList,
      ready: () => kernelListLoadedAt > 0,
    },
    {
      key: "queue",
      load: refreshKernelPolicyQueue,
      ready: () => kernelQueueLoadedAt > 0,
    },
    {
      key: "pubkeys",
      load: refreshKernelPubKeys,
      ready: () => kernelPubKeysLoadedAt > 0,
    },
    {
      key: "defaults",
      load: loadDefaults,
      ready: () => defaultsLoaded === true,
    },
    {
      key: "upstream",
      load: loadSubscriptions,
      ready: () => subscriptionsLoadedAt > 0,
    },
    {
      key: "providers",
      load: async () => {
        await Promise.all([loadProviders(), loadProviderSelection()]);
      },
      ready: () => providersLoadedAt > 0 && providerSelectionLoadedAt > 0,
    },
  ];

  adminPrefetchPromise = Promise.all(tasks.map((task) => runAdminPrefetchTask(runId, task))).then((results) => {
    if (runId !== adminPrefetchRunId) return { ready: 0, failed: 0, skipped: 0 };
    updateAccessApiKeysSummary();
    updateAccessGithubSummary();
    updateAccessPubkeysSummary();
    const ready = results.filter((result) => result === "ready").length;
    const failed = results.filter((result) => result === "failed").length;
    const skipped = results.filter((result) => result === "skipped").length;
    setLoadingSummary(failed > 0 ? "Admin views prepared with unavailable data." : "Admin views prepared.");
    return { ready, failed, skipped };
  });

  return adminPrefetchPromise;
};

const updateViewAccess = () => {
  Object.entries(viewTabs).forEach(([key, tab]) => {
    setTabState(tab, key === currentAdminView, canAccessView(key));
  });
  if (!Object.keys(viewTabs).some((key) => key === currentAdminView && canAccessView(key))) {
    const firstAvailableTab = Object.entries(viewTabs).find(([key]) => canAccessView(key))?.[1];
    if (firstAvailableTab) firstAvailableTab.tabIndex = 0;
  }
};

const syncVisibleAdminView = () => {
  const visibleView = canAccessView(currentAdminView) ? currentAdminView : ADMIN_VIEW_DEFAULT;
  Object.entries(viewSections).forEach(([key, section]) => {
    section.hidden = key !== visibleView;
  });
};

const loadAdminView = (view) => {
  if (!canAccessView(view)) return;
  supervisorView.setActive(view === "supervisor");
  if (view === "keys") {
    void ensureKeysLoaded();
  }
  if (view === "users") {
    void ensurePasskeyUsersLoaded();
  }
  if (view === "defaults") {
    void loadDefaults();
  }
  if (view === "kernel") {
    void loadKernelList();
    void ensureKernelPolicyQueueLoaded();
    void refreshAccessOverview();
  }
  if (view === "pubkeys") {
    void ensureKernelPubKeysLoaded();
  }
  if (view === "models") {
    void loadModelsWhitelist();
  }
  if (view === "analytics") {
    // The view can be revealed after a render that ran while it was hidden, which
    // could neither measure the chart nor place it on the newest edge.
    scheduleProviderCapacityChartResize();
    void loadProviders();
    void loadGeminiQuota();
    if (!providerCapacityLoadedForOpen) {
      providerCapacityLoadedForOpen = true;
      void loadProviderCapacity().then((loaded) => {
        if (!loaded) providerCapacityLoadedForOpen = false;
      });
    }
  } else {
    providerCapacityLoadedForOpen = false;
  }
  if (view === "providers") {
    // The picker shows provider health beside each row, so the analytics
    // snapshot is loaded here too; it is prefetched on sign-in either way.
    void loadProviders();
    void loadProviderSelection();
    void loadSubscriptions();
    void loadClaudeAdminState();
  }
  if (view === "errors" && (!errorsLoadedAt || Date.now() - errorsLoadedAt >= 10_000)) {
    void loadAdminErrors();
  }
};

const setAdminAccessState = (next) => {
  adminAccessState = {
    checked: next?.checked === true,
    isAdmin: next?.isAdmin === true,
    isSuperAdmin: next?.isSuperAdmin === true,
  };
  if (!adminAccessState.isAdmin) {
    renderPromptCacheWarnings();
    clearGeminiQuota();
    subscriptionsController?.abort();
    subscriptionsController = null;
    subscriptionsLoading = false;
    subscriptionsLoadId += 1;
    claudeAdminLoadId += 1;
    claudeAdminLoading = false;
    latestSubscriptions = null;
    latestClaudeAdminState = null;
    subscriptionsLoadedAt = 0;
    subscriptionsError = "";
    renderAccessSubscriptions();
    renderSubscriptionManagement();
  }
  document.body.dataset.authScope = adminAccessState.isAdmin ? "admin" : "none";
  updateLoadingAuthStatus();
  syncLoadingGate();
  updateViewAccess();
  if (adminAccessState.isAdmin) {
    closeAutoOpenedAuthWidget();
  } else if (adminAccessState.checked) {
    closeAutoOpenedAuthWidget();
  }
  if (pendingAdminView && canAccessView(pendingAdminView)) {
    const view = pendingAdminView;
    pendingAdminView = null;
    setAdminView(view, { hashMode: "replace" });
  } else if (
    pendingAdminView &&
    adminAccessState.checked &&
    adminAccessState.isAdmin &&
    !canAccessView(pendingAdminView)
  ) {
    pendingAdminView = null;
    setAdminView(ADMIN_VIEW_AUTHENTICATED_DEFAULT, { hashMode: "replace", allowInaccessible: false });
  } else if (adminAccessState.checked && !adminAccessState.isAdmin && !canAccessView(currentAdminView)) {
    currentAdminView = ADMIN_VIEW_DEFAULT;
    syncVisibleAdminView();
    updateViewAccess();
  } else if (adminAccessState.checked && adminAccessState.isAdmin && currentAdminView === ADMIN_VIEW_DEFAULT) {
    setAdminView(ADMIN_VIEW_AUTHENTICATED_DEFAULT, { allowInaccessible: false });
  } else if (adminAccessState.checked && adminAccessState.isAdmin && !canAccessView(currentAdminView)) {
    setAdminView(ADMIN_VIEW_AUTHENTICATED_DEFAULT, { hashMode: "replace", allowInaccessible: false });
  } else {
    syncVisibleAdminView();
    loadAdminView(currentAdminView);
  }
  if (adminAccessState.isAdmin) {
    globalThis.requestAnimationFrame(() => {
      globalThis.setTimeout(() => {
        if (adminAccessState.isAdmin) void startAdminPrefetch();
      }, 0);
    });
  }
};

const setAdminView = (view, options = {}) => {
  const nextView = normalizeAdminView(view);
  const allowInaccessible = options.allowInaccessible === true;
  if (!allowInaccessible && !canAccessView(nextView)) {
    if (adminAccessState.checked && adminAccessState.isAdmin) {
      pendingAdminView = null;
      setAdminView(ADMIN_VIEW_AUTHENTICATED_DEFAULT, { hashMode: "replace", allowInaccessible: false });
      return false;
    }
    pendingAdminView = nextView;
    if (!canAccessView(currentAdminView)) currentAdminView = ADMIN_VIEW_DEFAULT;
    syncVisibleAdminView();
    updateViewAccess();
    if (!isAdminAuthCheckPending()) {
      openAuthWidgetForAuth({ focus: options.focusAuth === true });
    }
    return false;
  }
  currentAdminView = nextView;
  pendingAdminView = null;
  syncVisibleAdminView();
  updateViewAccess();
  if (viewTabs[nextView]) revealTabInList(viewTabs[nextView]);
  storage.set(STORAGE_KEYS.view, nextView);
  syncAdminHash(nextView, options.hashMode);
  loadAdminView(nextView);
  return true;
};

const switchKeysView = (view) => {
  currentKeyView = view;
  setTabState(keysTabAll, view === "all");
  setTabState(keysTabActive, view === "active");
  setTabState(keysTabExpired, view === "expired");
  setTabState(keysTabRevoked, view === "revoked");
  if (allKeys.length) {
    renderKeys(allKeys, view);
  } else {
    setKeyListMessage("Sign in with Passport to load API keys.");
    setKeysBadge("unknown", "Not loaded");
  }
};

const computeExpiresAtMs = (preset) => {
  if (preset === "forever") return -1;
  const dayMs = 24 * 60 * 60 * 1000;
  const now = Date.now();
  switch (preset) {
    case "day":
      return now + dayMs;
    case "week":
      return now + 7 * dayMs;
    case "month":
      return now + 30 * dayMs;
    case "quarter":
      return now + 91 * dayMs;
    case "year":
      return now + 365 * dayMs;
    default:
      return -1;
  }
};

const markAdminAuthUnavailable = () => {
  setAuthBadge("unknown", "Connection unavailable. Retrying...");
  if (!adminAccessState.checked) setPasskeyStatus("unknown", "Checking saved sign-in. Retrying...");
  if (!document.hidden && !adminAuthRetryTimer) {
    adminAuthRetryTimer = globalThis.setTimeout(() => {
      adminAuthRetryTimer = 0;
      void testAdminToken();
    }, 5000);
  }
};

const testAdminToken = async ({ allowBearerFallback = true } = {}) => {
  globalThis.clearTimeout(adminAuthRetryTimer);
  adminAuthRetryTimer = 0;
  const token = getAdminToken();
  setAuthBadge("unknown", "Checking...");
  try {
    const requestAuth = async (headers) => {
      const res = await fetchWithCredentials(apiUrl("/uos/auth"), {
        headers,
        cache: "no-store",
      });
      return { res, data: await res.json().catch(() => null) };
    };
    let authResult;
    if (isRemoteRelayOrigin()) {
      authResult = await requestAuth({});
      relaySessionActive =
        authResult.res.ok &&
        authResult.data?.auth?.is_admin === true &&
        authResult.data?.auth?.method?.kind === "passkey_session";
      if (!relaySessionActive && token && allowBearerFallback) {
        authResult = await requestAuth({ Authorization: `Bearer ${token}` });
      }
    } else {
      authResult = await requestAuth(token ? { Authorization: `Bearer ${token}` } : {});
    }
    const { res, data } = authResult;
    if (!res.ok) {
      if (res.status !== 401 && res.status !== 403) {
        markAdminAuthUnavailable();
        return false;
      }
      passportSessionActive = false;
      clearAdminSnapshotScope();
      setAuthBadge("bad", data?.error?.message ?? "Unauthorized");
      setAdminAccessState({ checked: true, isAdmin: false, isSuperAdmin: false });
      setSignedInState(false);
      return false;
    }
    if (typeof data?.auth?.is_admin !== "boolean") {
      markAdminAuthUnavailable();
      return false;
    }
    if (!data.auth.is_admin) {
      passportSessionActive = false;
      clearAdminSnapshotScope();
      setAuthBadge("bad", "Not admin");
      setAdminAccessState({ checked: true, isAdmin: false, isSuperAdmin: false });
      setSignedInState(false);
      return false;
    }
    const kind = data?.auth?.method?.kind;
    passportSessionActive = kind === "passport_session";
    const isSuperAdmin = data?.auth?.is_super_admin === true;
    setAuthBadge("ok", kind ? `OK (${formatAuthMethodLabel(kind)})` : "OK");
    setAdminSnapshotScopeFromAuth(data.auth);
    setAdminAccessState({ checked: true, isAdmin: true, isSuperAdmin });
    void hydrateAdminSnapshots();
    setSignedInState(true, {
      canRegisterPasskey: true,
      deviceRegistered: hasAuthPasskeyCredential(data?.auth) || hasStoredPasskeyCredentials(),
      statusText: formatAuthSessionLabel(data?.auth),
    });
    return true;
  } catch {
    markAdminAuthUnavailable();
    return false;
  }
};

const scheduleTokenCheck = debounce(() => {
  void testAdminToken();
}, 500);

const createKey = async () => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setCreateBadge("bad", "Missing token");
    setAuthBadge("bad", "Missing token");
    tokenInput.focus();
    return;
  }

  const name = keyNameInput.value.trim();
  if (!name) {
    setCreateBadge("bad", "Name required");
    keyNameInput.focus();
    return;
  }

  const expiresPreset = keyExpiresSelect.value;
  const expiresAtMs = computeExpiresAtMs(expiresPreset);

  let usageLimit;
  if (keyUsageLimitUnlimitedInput.checked) {
    usageLimit = -1;
  } else {
    usageLimit = parseFiniteUsageLimit(keyUsageLimitInput.value);
    if (usageLimit === null) {
      setCreateBadge("bad", "Rate limit must be a non-negative number");
      keyUsageLimitInput.focus();
      return;
    }
  }

  const windowResult = parseKernelWindowValue(keyUsageWindowInput.value, setCreateBadge);
  if (!windowResult.ok) return;
  const paidFallbackEnabled = keyPaidFallbackEnabledInput.checked;
  let paidFallbackLimitCredits = 0;
  if (paidFallbackEnabled) {
    if (keyPaidFallbackLimitUnlimitedInput.checked) {
      paidFallbackLimitCredits = -1;
    } else {
      const parsed = parseFinitePaidFallbackLimit(keyPaidFallbackLimitInput.value);
      if (parsed === null) {
        setCreateBadge("bad", "Fallback cap must be a positive number or Unlimited");
        keyPaidFallbackLimitInput.focus();
        return;
      }
      paidFallbackLimitCredits = parsed;
    }
  }
  const payload = {
    name,
    expires_at_ms: expiresAtMs,
    usage_limit_requests: usageLimit,
    paid_fallback_enabled: paidFallbackEnabled,
    paid_fallback_limit_credits: paidFallbackLimitCredits,
  };
  if (windowResult.value !== null) payload.window_ms = windowResult.value;

  clearCreateResult();
  setCreateBadge("unknown", paidFallbackEnabled ? "Initializing Metered..." : "Creating...");
  createKeyBtn.disabled = true;

  try {
    const res = await fetch(apiUrl("/admin/api-keys"), {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        Authorization: `Bearer ${token}`,
      },
      body: JSON.stringify(payload),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      setCreateBadge("bad", "Error");
      createResult.textContent = data?.error?.message ?? "Request failed.";
      createResult.hidden = false;
      toast.error("Create failed", { description: data?.error?.message ?? "Request failed." });
      return;
    }

    const lines = [
      `token: ${data?.token ?? ""}`,
      `id: ${data?.id ?? ""}`,
      `name: ${data?.name ?? name}`,
      `prefix: ${data?.prefix ?? ""}`,
      `rate_limit: ${data?.usage_limit_requests === -1 ? "unlimited" : (data?.usage_limit_requests ?? "")}`,
      `window_ms: ${formatWindowMs(data?.window_ms)}`,
      `paid_fallback: ${
        (typeof data?.paid_fallback_enabled === "boolean" ? data.paid_fallback_enabled : paidFallbackEnabled)
          ? "enabled"
          : "disabled"
      }`,
      `paid_fallback_limit: ${formatPaidFallbackLimit(
        typeof data?.paid_fallback_limit_credits === "number"
          ? data.paid_fallback_limit_credits
          : paidFallbackLimitCredits
      )}`,
      `created_at: ${formatDate(data?.created_at_ms)}`,
      `expires_at: ${formatExpires(data?.expires_at_ms)}`,
    ];
    createResult.textContent = lines.join("\n").trim();
    createResult.hidden = false;
    setCreateBadge("ok", "Created");
    toast.success("API key created", { description: "Copy the token now — it won't be shown again." });
    keyNameInput.value = "";
    keyUsageWindowInput.value = "";
    keyUsageLimitUnlimitedInput.checked = false;
    keyUsageLimitInput.value = String(DEFAULT_FINITE_USAGE_LIMIT);
    keyPaidFallbackEnabledInput.checked = false;
    keyPaidFallbackLimitUnlimitedInput.checked = false;
    keyPaidFallbackLimitInput.value = String(DEFAULT_FINITE_PAID_FALLBACK_LIMIT);
    syncCreateUsageLimitControls();
    syncCreatePaidFallbackControls();
    void refreshKeys();
  } catch {
    setCreateBadge("bad", "Error");
    createResult.textContent = "Request failed.";
    createResult.hidden = false;
    toast.error("Create failed", { description: "Request failed." });
  } finally {
    createKeyBtn.disabled = false;
  }
};

const refreshKeys = async () => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKeysBadge("bad", "Missing token");
    setKeyListMessage("Sign in with Passport to load API keys.");
    updateAccessApiKeysSummary();
    return;
  }

  if (keysLoading) return;
  keysLoading = true;
  if (keysLoadedAt) {
    setKeysBadge("unknown", "Cached · refreshing");
  } else {
    setKeysBadge("unknown", "Loading...");
    setKeysListLoading();
  }

  try {
    const res = await fetch(apiUrl("/admin/api-keys?include_usage=1"), {
      headers: { Authorization: `Bearer ${token}` },
      cache: "no-store",
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      if (keysLoadedAt) {
        setKeysBadge("unknown", "Cached · refresh unavailable");
        return;
      }
      setKeysBadge("bad", data?.error?.message ?? "Error");
      setKeyListMessage("Failed to load API keys.");
      return;
    }
    const keys = Array.isArray(data?.data) ? data.data : [];
    allKeys = keys;
    keysLoadedAt = Date.now();
    renderKeys(allKeys, currentKeyView);
    void ensureKeyChangesLoaded({ force: true });
  } catch {
    if (keysLoadedAt) {
      setKeysBadge("unknown", "Cached · offline");
      return;
    }
    allKeys = [];
    setKeysBadge("bad", "Offline");
    setKeyListMessage("Failed to load API keys.");
  } finally {
    keysLoading = false;
    updateAccessApiKeysSummary();
  }
};

const ensureKeysLoaded = async () => {
  if (currentAdminView !== "keys") return;
  if (keysLoading) return;
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKeysBadge("bad", "Missing token");
    setKeyListMessage("Sign in with Passport to load API keys.");
    return;
  }
  if (keysLoadedAt && Date.now() - keysLoadedAt < 10_000) {
    renderKeys(allKeys, currentKeyView);
    void ensureKeyChangesLoaded();
    return;
  }
  await refreshKeys();
};

let keyChangesCursor = null;
let keyChangesLoading = false;
let keyChangesLoadedAt = 0;

const formatKeyChangeAction = (action) => {
  switch (action) {
    case "create":
      return "Created";
    case "update":
      return "Updated";
    case "revoke":
      return "Revoked";
    case "unrevoke":
      return "Unrevoked";
    case "delete":
      return "Deleted";
    default:
      return "Changed";
  }
};

const formatKeyChangeActor = (actor) => {
  if (!actor || typeof actor !== "object") return "Unknown actor";
  const label = typeof actor.principal_label === "string" && actor.principal_label ? actor.principal_label : null;
  const principalId = typeof actor.principal_id === "string" && actor.principal_id ? actor.principal_id : null;
  if (actor.kind === "passkey_user") {
    return label ? `Passkey user ${label}` : `Passkey user ${principalId ?? "unknown"}`;
  }
  if (actor.kind === "shared_admin_credential") return "Shared admin credential";
  if (actor.kind === "local_admin") return "Local admin (admin auth disabled)";
  return "Unknown actor";
};

const formatKeyChangeFieldValue = (field, value) => {
  if (field === "expires_at_ms" && value === -1) return "Never";
  if (field === "revoked_at_ms" && value === null) return "cleared";
  if (field === "reset_usage") return value ? "yes" : "no";
  if (value === -1) return "Unlimited";
  if (value === true) return "enabled";
  if (value === false) return "disabled";
  if (typeof value === "number") return formatNumber(value);
  return String(value ?? "unknown");
};

const formatKeyChangeFields = (changed) => {
  if (!changed || typeof changed !== "object") return "No policy fields changed";
  const entries = Object.entries(changed);
  if (!entries.length) return "No policy fields changed";
  return entries.map(([field, value]) => `${field}=${formatKeyChangeFieldValue(field, value)}`).join(" · ");
};

const createKeyChangeRow = (event) => {
  const row = document.createElement("div");
  row.dataset.key = "change";
  row.dataset.keyChangeItem = "item";
  row.setAttribute("role", "listitem");

  const header = document.createElement("div");
  header.dataset.keyChangeHeader = "header";
  const title = document.createElement("strong");
  title.textContent = `${formatKeyChangeAction(event.action)} · ${
    typeof event.target_key_name === "string" && event.target_key_name
      ? event.target_key_name
      : formatOptionalText(event.target_key_id)
  }`;
  const time = document.createElement("span");
  time.textContent = formatDate(event.at_ms);
  header.appendChild(title);
  header.appendChild(time);

  const fields = document.createElement("div");
  fields.dataset.keyChangeFields = "fields";
  fields.textContent = formatKeyChangeFields(event.changed);

  const meta = document.createElement("div");
  meta.dataset.keyChangeFields = "fields";
  meta.textContent = `Actor: ${formatKeyChangeActor(event.actor)} · Key ${formatOptionalText(
    event.target_key_id
  )} · Request ${formatOptionalText(event.request_id)}`;

  row.appendChild(header);
  row.appendChild(fields);
  row.appendChild(meta);
  return row;
};

const loadKeyChanges = async (options = {}) => {
  if (keyChangesLoading) return;
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setBadge(keyChangesBadge, "bad", "Missing token");
    return;
  }
  keyChangesLoading = true;
  keyChangesLoadMoreBtn.disabled = true;
  setBadge(keyChangesBadge, "unknown", options.append ? "Loading older..." : "Loading...");
  try {
    const url = new URL(apiUrl("/admin/api-keys/changes"));
    url.searchParams.set("limit", String(KEY_CHANGES_LIMIT));
    if (options.append && keyChangesCursor) url.searchParams.set("cursor", keyChangesCursor);
    const res = await fetch(url.toString(), {
      headers: { Authorization: `Bearer ${token}` },
      cache: "no-store",
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      setBadge(keyChangesBadge, "bad", data?.error?.message ?? "Error");
      return;
    }
    const events = Array.isArray(data?.data) ? data.data : [];
    keyChangesCursor = typeof data?.next_cursor === "string" && data.next_cursor ? data.next_cursor : null;
    keyChangesLoadedAt = Date.now();
    if (!options.append) keyChangesList.textContent = "";
    if (!options.append && events.length === 0) {
      const message = document.createElement("p");
      message.dataset.empty = "key-changes";
      message.textContent = "No key changes recorded yet.";
      keyChangesList.appendChild(message);
    } else {
      events.forEach((event) => keyChangesList.appendChild(createKeyChangeRow(event)));
    }
    keyChangesLoadMoreBtn.hidden = !keyChangesCursor;
    const retentionDays = typeof data?.retention_days === "number" ? data.retention_days : 90;
    keyChangesSummary.textContent = `${
      options.append
        ? `Showing ${formatPlural(events.length, "older change")}`
        : `${formatPlural(events.length, "change")} shown`
    } · retained ${retentionDays} days`;
    setBadge(keyChangesBadge, "ok", options.append ? "Loaded older" : formatPlural(events.length, "change"));
  } catch {
    setBadge(keyChangesBadge, "bad", "Offline");
  } finally {
    keyChangesLoading = false;
    keyChangesLoadMoreBtn.disabled = false;
  }
};

const ensureKeyChangesLoaded = async (options = {}) => {
  if (currentAdminView !== "keys") return;
  if (keyChangesLoading) return;
  if (!options.force && keyChangesLoadedAt && Date.now() - keyChangesLoadedAt < 10_000) return;
  await loadKeyChanges();
};

const updateKeyRevocationState = (id, revokedAtMs) => {
  let updated = false;
  allKeys = allKeys.map((key) => {
    if (key?.id !== id) return key;
    updated = true;
    return { ...key, revoked_at_ms: revokedAtMs };
  });
  if (updated) {
    keysLoadedAt = Date.now();
    renderKeys(allKeys, currentKeyView);
    void ensureKeyChangesLoaded({ force: true });
  }
  return updated;
};

const revokeKey = async (id, name, button) => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKeysBadge("bad", "Missing token");
    tokenInput.focus();
    return;
  }
  if (!confirm(`Revoke API key "${name}"?`)) return;

  setKeysBadge("unknown", "Revoking...");
  if (button) button.disabled = true;

  try {
    const res = await fetch(apiUrl("/admin/api-keys/revoke"), {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        Authorization: `Bearer ${token}`,
      },
      body: JSON.stringify({ id }),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      setKeysBadge("bad", data?.error?.message ?? "Error");
      return;
    }
    updateKeyRevocationState(id, typeof data?.revoked_at_ms === "number" ? data.revoked_at_ms : Date.now());
    setKeysBadge("ok", `Revoked ${name}`);
    void refreshKeys();
  } catch {
    setKeysBadge("bad", "Offline");
  } finally {
    if (button) button.disabled = false;
  }
};

const unrevokeKey = async (id, name, button) => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKeysBadge("bad", "Missing token");
    tokenInput.focus();
    return;
  }

  setKeysBadge("unknown", "Unrevoking...");
  if (button) button.disabled = true;

  try {
    const res = await fetch(apiUrl("/admin/api-keys/unrevoke"), {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        Authorization: `Bearer ${token}`,
      },
      body: JSON.stringify({ id }),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      setKeysBadge("bad", data?.error?.message ?? "Error");
      return;
    }
    updateKeyRevocationState(id, null);
    const remainsExpired = isExpiredAt(allKeys.find((key) => key?.id === id)?.expires_at_ms);
    if (remainsExpired) {
      toast.info(`Unrevoked ${name}`, {
        description: "The key remains expired and cannot be used until its expiry is extended.",
      });
    }
    await refreshKeys();
    setKeysBadge(
      remainsExpired ? "warning" : "ok",
      remainsExpired ? `Unrevoked ${name} · remains expired` : `Unrevoked ${name}`
    );
  } catch {
    setKeysBadge("bad", "Offline");
  } finally {
    if (button) button.disabled = false;
  }
};

const deleteKey = async (id, name, button) => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setKeysBadge("bad", "Missing token");
    tokenInput.focus();
    return;
  }
  if (!confirm(`Permanently delete ${name}?`)) return;

  setKeysBadge("unknown", "Deleting...");
  if (button) button.disabled = true;

  try {
    const res = await fetch(apiUrl("/admin/api-keys"), {
      method: "DELETE",
      headers: {
        "Content-Type": "application/json",
        Authorization: `Bearer ${token}`,
      },
      body: JSON.stringify({ id }),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      setKeysBadge("bad", data?.error?.message ?? "Error");
      toast.error("Delete failed", { description: data?.error?.message ?? "Error" });
      return;
    }
    await refreshKeys();
    toast.success(`Deleted ${name}`);
  } catch {
    setKeysBadge("bad", "Offline");
    toast.error("Delete failed", { description: "Offline" });
  } finally {
    if (button) button.disabled = false;
  }
};

const formatModelLabel = (model) => {
  const label = typeof model?.display_name === "string" ? model.display_name : model?.slug;
  return label && label.trim() ? label : "unknown";
};

const clearMeteredQuotaDiagnostics = () => {
  meteredQuotaRemaining.textContent = "—";
  meteredQuotaProgress.hidden = true;
  meteredQuotaProgress.value = 0;
  meteredQuotaProgress.removeAttribute("aria-valuetext");
  meteredQuotaBalance.textContent = "—";
  meteredQuotaBaseline.textContent = "—";
  meteredQuotaLatestRefill.textContent = "—";
  meteredQuotaLatestRefill.removeAttribute("title");
  meteredQuotaInferredCredit.textContent = "—";
  meteredQuotaCache.textContent = "—";
  meteredQuotaConfidence.textContent = "—";
  meteredQuotaObserved.textContent = "—";
  meteredQuotaCycleStarted.textContent = "—";
};

const formatQuotaCredits = (value) =>
  typeof value === "number" && Number.isFinite(value) ? `${creditFormatter.format(value)} credits` : "—";

const formatQuotaLabel = (value) => {
  if (typeof value !== "string" || !value) return "—";
  return value.replaceAll("_", " ").replace(/^./, (first) => first.toUpperCase());
};

const renderMeteredQuotaDiagnostics = (diagnostics) => {
  clearMeteredQuotaDiagnostics();
  if (!diagnostics || typeof diagnostics !== "object") {
    setMeteredQuotaBadge("bad", "Unavailable");
    return;
  }
  if (diagnostics.configured !== true) {
    setMeteredQuotaBadge("unknown", "Not configured");
    return;
  }
  if (diagnostics.available !== true) {
    setMeteredQuotaBadge("bad", "Unavailable");
    return;
  }

  // This account's only balance surface is the token endpoint. It always
  // reports `unlimited_quota`, which is a token-scope flag rather than a funded
  // wallet, and its granted/available/used totals do not track the real
  // balance (a confirmed top-up moved them the wrong way). Inference responses
  // carry no balance header. There is no honest live balance, so no token
  // figure is displayed; the provider's real, event-derived outcome is shown in
  // the capacity panel.
  const tokenUsage =
    typeof diagnostics.total_available === "number" ||
    typeof diagnostics.total_granted === "number" ||
    typeof diagnostics.total_used === "number";
  const remaining =
    !tokenUsage && typeof diagnostics.remaining_percent === "number" && Number.isFinite(diagnostics.remaining_percent)
      ? Math.min(100, Math.max(0, diagnostics.remaining_percent))
      : null;
  if (remaining !== null) {
    const formatted = quotaPercentFormatter.format(remaining);
    meteredQuotaRemaining.textContent = `${formatted}%`;
    meteredQuotaProgress.value = remaining;
    meteredQuotaProgress.hidden = false;
    meteredQuotaProgress.setAttribute("aria-valuetext", `${formatted}% remaining`);
  } else {
    meteredQuotaRemaining.textContent = "Not reported";
  }

  if (tokenUsage) {
    meteredQuotaBalance.textContent = "Not reported";
    meteredQuotaBaseline.textContent = "Not applicable";
    meteredQuotaInferredCredit.textContent = "Not applicable";
  } else {
    meteredQuotaBalance.textContent = formatQuotaCredits(diagnostics.balance_credits);
    meteredQuotaBaseline.textContent = formatQuotaCredits(diagnostics.baseline_credits);
    meteredQuotaInferredCredit.textContent = formatQuotaCredits(diagnostics.last_inferred_credit_credits);
  }
  meteredQuotaCache.textContent = formatQuotaLabel(diagnostics.cache_state);
  meteredQuotaConfidence.textContent = formatQuotaLabel(diagnostics.confidence);
  meteredQuotaObserved.textContent =
    typeof diagnostics.observed_at_ms === "number" ? formatDate(diagnostics.observed_at_ms) : "—";
  meteredQuotaCycleStarted.textContent =
    typeof diagnostics.cycle_started_at_ms === "number" ? formatDate(diagnostics.cycle_started_at_ms) : "—";

  const refillAmount = formatQuotaCredits(diagnostics.latest_refill_amount_credits);
  const refillTime =
    typeof diagnostics.latest_refill_completed_at_ms === "number"
      ? formatDate(diagnostics.latest_refill_completed_at_ms)
      : "—";
  meteredQuotaLatestRefill.textContent =
    refillAmount === "—" && refillTime === "—" ? "—" : `${refillAmount} · ${refillTime}`;
  if (typeof diagnostics.latest_refill_id === "string" && diagnostics.latest_refill_id) {
    meteredQuotaLatestRefill.title = `Refill ${diagnostics.latest_refill_id}`;
  }

  const stale = diagnostics.cache_state === "stale";
  setMeteredQuotaBadge(stale ? "unknown" : "ok", stale ? "Stale cache" : "Observed");
};

const applyDefaultsSnapshot = (snapshot, defaults, options = {}) => {
  if (!Array.isArray(snapshot?.models) || !snapshot.models.length) return null;
  const models = snapshot.models;
  defaultsModelMap = new Map(models.map((model) => [model.slug, model]));
  if (snapshot.meta) updateDefaultsMeta(snapshot.meta, models);
  const modelOptions = models.map((model) => ({ value: model.slug, label: formatModelLabel(model) }));
  const preferredModel = options.preserveInputs ? defaultsModelSelect.value : (defaults?.model ?? "");
  const selectedModel = setSelectOptions(defaultsModelSelect, modelOptions, preferredModel, "No models available");
  const preferredReasoning = options.preserveInputs
    ? defaultsReasoningSelect.value
    : (defaults?.reasoning_effort ?? "");
  const selectedReasoning = updateReasoningOptions(selectedModel, preferredReasoning);
  if (!options.preserveInputs) {
    if (typeof defaults?.kernel_policy_limit_requests === "number") {
      defaultsKernelLimitInput.value = String(Math.trunc(defaults.kernel_policy_limit_requests));
    }
    if (typeof defaults?.kernel_policy_window_ms === "number") {
      defaultsKernelWindowInput.value = String(Math.trunc(defaults.kernel_policy_window_ms));
    }
  }
  return { selectedModel, selectedReasoning };
};

const setSelectOptions = (select, options, selected, emptyLabel) => {
  select.textContent = "";
  if (!options.length) {
    const opt = document.createElement("option");
    opt.value = "";
    opt.textContent = emptyLabel;
    select.appendChild(opt);
    select.disabled = true;
    return "";
  }
  select.disabled = false;
  options.forEach((option) => {
    const opt = document.createElement("option");
    opt.value = option.value;
    opt.textContent = option.label;
    select.appendChild(opt);
  });
  const next = options.some((option) => option.value === selected) ? selected : options[0].value;
  select.value = next;
  return next;
};

const updateDefaultsMeta = () => {};

const updateReasoningOptions = (modelSlug, preferred) => {
  const model = defaultsModelMap.get(modelSlug);
  return updateReasoningSelectForModel(defaultsReasoningSelect, model, preferred);
};

const defaultsTarget = () => apiUrl("/admin/defaults");
const clearDefaultsSaveQueue = () => {
  cancelDefaultsSaveSchedule();
  defaultsSaveQueued = false;
  defaultsSaveQueuedTarget = "";
};
const queueDefaultsSave = () => {
  defaultsSaveQueued = true;
  defaultsSaveQueuedTarget = defaultsTarget();
};
const scheduleQueuedDefaultsSave = (loadTarget) => {
  if (!defaultsSaveQueued) return;
  if (defaultsSaveQueuedTarget !== loadTarget || defaultsTarget() !== loadTarget) {
    clearDefaultsSaveQueue();
    return;
  }
  scheduleDefaultsSave();
};

const loadDefaults = async (options = {}) => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setDefaultsBadge("bad", "Missing token");
    clearMeteredQuotaDiagnostics();
    setMeteredQuotaBadge("unknown", "Not loaded");
    return;
  }

  const loadId = ++defaultsLoadId;
  const preserveInputs = options.preserveInputs === true;
  const loadTarget = defaultsTarget();
  if (!preserveInputs) {
    defaultsTouched = false;
    defaultsEditRevision += 1;
    clearDefaultsSaveQueue();
  }
  defaultsLoaded = false;
  setDefaultsBadge("unknown", defaultsLoadedAt ? "Cached · refreshing" : "Loading...");
  setMeteredQuotaBadge("unknown", defaultsLoadedAt ? "Cached · refreshing" : "Loading...");
  try {
    const [modelsRes, defaultsRes] = await Promise.all([
      fetch(apiUrl("/admin/codex/models"), {
        headers: { Authorization: `Bearer ${token}` },
        cache: "no-store",
      }),
      fetch(apiUrl("/admin/defaults"), {
        headers: { Authorization: `Bearer ${token}` },
        cache: "no-store",
      }),
    ]);
    if (loadId !== defaultsLoadId) return;
    const modelsPayload = await modelsRes.json().catch(() => null);
    if (!modelsRes.ok) {
      if (defaultsLoadedAt) {
        defaultsLoaded = true;
        setDefaultsBadge("unknown", "Cached · refresh unavailable");
        setMeteredQuotaBadge("unknown", "Cached · refresh unavailable");
        scheduleQueuedDefaultsSave(loadTarget);
        return;
      }
      setDefaultsBadge("bad", modelsPayload?.error?.message ?? "Error");
      return;
    }
    const snapshot = modelsPayload?.data ?? null;
    const models = Array.isArray(snapshot?.models)
      ? snapshot.models.filter((model) => typeof model?.slug === "string")
      : [];
    defaultsModelMap = new Map(models.map((model) => [model.slug, model]));
    updateDefaultsMeta(snapshot, models);

    const defaultsPayload = await defaultsRes.json().catch(() => null);
    if (!defaultsRes.ok) {
      if (defaultsLoadedAt) {
        defaultsLoaded = true;
        setDefaultsBadge("unknown", "Cached · refresh unavailable");
        setMeteredQuotaBadge("unknown", "Cached · refresh unavailable");
        scheduleQueuedDefaultsSave(loadTarget);
        return;
      }
      setDefaultsBadge("bad", defaultsPayload?.error?.message ?? "Error");
      renderMeteredQuotaDiagnostics(null);
      return;
    }
    renderMeteredQuotaDiagnostics(defaultsPayload?.metered_quota);

    if (!models.length) {
      setDefaultsBadge("bad", "No models");
      setSelectOptions(defaultsModelSelect, [], "", "No models available");
      setReasoningPlaceholder(defaultsReasoningSelect, "No reasoning levels");
      return;
    }

    const serverDefaults = {
      model: typeof defaultsPayload?.defaults?.model === "string" ? defaultsPayload.defaults.model : "",
      reasoning_effort:
        typeof defaultsPayload?.defaults?.reasoning_effort === "string"
          ? defaultsPayload.defaults.reasoning_effort
          : "",
      kernel_policy_limit_requests:
        typeof defaultsPayload?.defaults?.kernel_policy_limit_requests === "number"
          ? Math.trunc(defaultsPayload.defaults.kernel_policy_limit_requests)
          : DEFAULT_KERNEL_POLICY_LIMIT,
      kernel_policy_window_ms:
        typeof defaultsPayload?.defaults?.kernel_policy_window_ms === "number"
          ? Math.trunc(defaultsPayload.defaults.kernel_policy_window_ms)
          : DEFAULT_KERNEL_POLICY_WINDOW_MS,
    };
    const result = applyDefaultsSnapshot({ models, meta: snapshot }, serverDefaults, {
      preserveInputs: preserveInputs || defaultsTouched,
    });
    defaultsLoaded = true;
    defaultsLoadedAt = Date.now();
    scheduleQueuedDefaultsSave(loadTarget);
    if (!defaultsTouched && result) {
      setDefaultsBadge("ok", `${result.selectedModel} · ${result.selectedReasoning}`);
    }
  } catch {
    if (defaultsLoadedAt) {
      defaultsLoaded = true;
      setDefaultsBadge("unknown", "Cached · offline");
      setMeteredQuotaBadge("unknown", "Cached · offline");
      scheduleQueuedDefaultsSave(loadTarget);
      return;
    }
    setDefaultsBadge("bad", "Offline");
    renderMeteredQuotaDiagnostics(null);
  }
};

// ── Model whitelist picker ───────────────────────────────────────────────────
// The public Models page renders providers, reasoning tiers, and context sizes
// for each catalog entry; this panel reuses that presentation with a checkbox
// per model so an operator can switch visibility on and off.
//
// Provider presentation — label, tier, detail, endpoints, and health key — is
// returned by `/admin/providers/selection` and kept in one dictionary both tabs
// render from, so a provider this panel has never heard of needs no edit here.
let providerRoster = [];
let providerTiers = [];
const providerLabelFor = (id) => providerRosterEntry(id)?.label ?? id;
const providerTierLabelFor = (tier) => providerTiers.find((entry) => entry.id === tier)?.label ?? tier;
const providerIntegrationUnavailable = (entry) => Boolean(entry.setup_status && entry.setup_status !== "configured");
const modelProviderFilterEntries = () =>
  providerRoster.filter((entry) => entry.selectable !== false && !providerIntegrationUnavailable(entry));
const MODEL_REASONING_ORDER = ["none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"];
const MODEL_TOKEN_FORMAT = new Intl.NumberFormat("en-US");
const MODEL_DATE_FORMAT = new Intl.DateTimeFormat(undefined, { year: "numeric", month: "short", day: "2-digit" });
const MODEL_SORT_STORAGE_KEY = "uos_ai.admin.models_sort";
const MODEL_PROVIDER_STORAGE_KEY = "uos_ai.admin.models_provider";
const MODEL_ONLY_SELECTED_STORAGE_KEY = "uos_ai.admin.models_only_selected";

/** Discovered catalog entries, the staged selection, and the last saved selection. */
let modelsCatalog = [];
let modelsCatalogSources = {};
let modelsSelection = new Set();
let modelsSavedSelection = new Set();
let modelsProviderFilter = "all";
let modelsVisibleIds = new Set();
let modelsLoadedAt = 0;
let modelsLoadId = 0;
let modelsSaving = false;
let modelsSaveError = "";

const setModelsWhitelistBadge = (state, text) => setBadge(modelsWhitelistBadge, state, text);

const modelsSelectedIds = () => [...modelsSelection].sort();

/**
 * Saved identifiers the discovered catalog no longer contains. They cannot be
 * unchecked from the picker, and while they are saved they keep the filter
 * active, so the panel has to surface them and offer to drop them.
 */
const modelsMissingIds = () => {
  const catalogIds = new Set(modelsCatalog.map((entry) => entry.id));
  return [...modelsSelection].filter((id) => !catalogIds.has(id)).sort();
};

const modelsHasUnsavedChanges = () =>
  modelsSelection.size !== modelsSavedSelection.size ||
  [...modelsSelection].some((id) => !modelsSavedSelection.has(id));

const modelsSelectionFromIds = (ids) =>
  new Set(Array.isArray(ids) ? ids.filter((id) => typeof id === "string" && id) : []);

/**
 * The staged selection once a save lands. Checkboxes stay live while the save
 * is pending, so the saved list is the base and every check or uncheck made
 * after Save was clicked is replayed on top: a later edit stays staged, and
 * unsaved, instead of being replaced by the response.
 */
const modelsSelectionAfterSave = (submittedIds) => {
  const submitted = new Set(submittedIds);
  const next = new Set(modelsSavedSelection);
  for (const id of submitted) {
    if (!modelsSelection.has(id)) next.delete(id);
  }
  for (const id of modelsSelection) {
    if (!submitted.has(id)) next.add(id);
  }
  return next;
};

const modelsPositiveTokenCount = (value) =>
  typeof value === "number" && Number.isSafeInteger(value) && value > 0 ? value : null;

const modelsCreatedSeconds = (entry) =>
  typeof entry?.created === "number" && Number.isSafeInteger(entry.created) && entry.created > 0 ? entry.created : 0;

/** Reasoning tiers advertised by an entry, ordered from cheapest to most expensive. */
const modelsReasoningLevels = (value) => {
  if (!Array.isArray(value)) return [];
  const levels = value
    .map((level) => (typeof level === "string" ? level : level?.effort))
    .filter((level) => typeof level === "string" && level.length > 0);
  return [...new Set(levels)].sort((left, right) => {
    const leftIndex = MODEL_REASONING_ORDER.indexOf(left);
    const rightIndex = MODEL_REASONING_ORDER.indexOf(right);
    return (
      (leftIndex < 0 ? MODEL_REASONING_ORDER.length : leftIndex) -
      (rightIndex < 0 ? MODEL_REASONING_ORDER.length : rightIndex)
    );
  });
};

const modelsReasoningFor = (entry) => {
  const advertised = modelsReasoningLevels(entry?.supported_reasoning_levels);
  if (advertised.length) {
    return {
      levels: advertised,
      defaultLevel: entry.default_reasoning_effort ?? null,
    };
  }
  // The catalog endpoint serves the tiers a source actually published, so there
  // is no client-side table left to consult for the ones it omits.
  return null;
};

const modelsEntryMatchesQuery = (entry, query) => {
  if (!query) return true;
  const reasoning = modelsReasoningFor(entry);
  const contextWindow = modelsPositiveTokenCount(entry.context_window_tokens);
  const maxContextWindow = modelsPositiveTokenCount(entry.max_context_window_tokens);
  const autoCompact = modelsPositiveTokenCount(entry.auto_compact_token_limit_tokens);
  const contextSearch = [
    contextWindow && MODEL_TOKEN_FORMAT.format(contextWindow),
    maxContextWindow && MODEL_TOKEN_FORMAT.format(maxContextWindow),
    autoCompact && MODEL_TOKEN_FORMAT.format(autoCompact),
    contextWindow ? "context compact compression" : "",
  ]
    .filter(Boolean)
    .join(" ")
    .toLowerCase();
  return (
    String(entry.id ?? "")
      .toLowerCase()
      .includes(query) ||
    (entry.providers ?? []).some((provider) => providerLabelFor(provider.id).toLowerCase().includes(query)) ||
    reasoning?.levels?.some((level) => level.includes(query)) ||
    contextSearch.includes(query)
  );
};

const modelsFilterIsActive = () =>
  modelsProviderFilter !== "all" || modelsOnlySelectedInput.checked || modelsSearchInput.value.trim().length > 0;

/** Entries passing the current search, provider, and checked-only filters, in the selected order. */
const modelsVisibleEntries = () => {
  const query = modelsSearchInput.value.trim().toLowerCase();
  const onlySelected = modelsOnlySelectedInput.checked;
  const visible = modelsCatalog.filter((entry) => {
    if (
      modelsProviderFilter !== "all" &&
      !(entry.providers ?? []).some((provider) => provider.id === modelsProviderFilter)
    )
      return false;
    if (onlySelected && !modelsSelection.has(entry.id)) return false;
    return modelsEntryMatchesQuery(entry, query);
  });
  const sorted =
    modelsSortSelect.value === "created"
      ? visible.sort(
          (left, right) => modelsCreatedSeconds(right) - modelsCreatedSeconds(left) || left.id.localeCompare(right.id)
        )
      : visible.sort((left, right) => left.id.localeCompare(right.id));
  return sorted;
};

const modelsProviderCounts = () => {
  const counts = new Map([["all", modelsCatalog.length], ...providerRoster.map((entry) => [entry.id, 0])]);
  for (const entry of modelsCatalog) {
    for (const provider of entry.providers ?? []) {
      if (counts.has(provider.id)) counts.set(provider.id, counts.get(provider.id) + 1);
    }
  }
  return counts;
};

const buildModelProviderFilterChip = (id, label) => {
  const button = document.createElement("button");
  button.id = `models-whitelist-provider-${id}`;
  button.type = "button";
  button.dataset.modelProvider = id;
  button.setAttribute("aria-pressed", id === modelsProviderFilter ? "true" : "false");
  const count = document.createElement("span");
  count.dataset.modelFilterCount = "";
  count.textContent = "0";
  button.append(label, " ", count);
  return button;
};

const updateModelProviderFilterChips = () => {
  const counts = modelsProviderCounts();
  for (const button of modelsProviderFilters.querySelectorAll("[data-model-provider]")) {
    const id = button.dataset.modelProvider;
    const count = counts.get(id) ?? 0;
    button.setAttribute("aria-pressed", id === modelsProviderFilter ? "true" : "false");
    button.disabled = id !== "all" && count === 0;
    const countElement = button.querySelector("[data-model-filter-count]");
    if (countElement) countElement.textContent = formatNumber(count);
    button.title = modelsCatalogSources?.[id]?.configured === false ? `${providerLabelFor(id)} is not configured` : "";
  }
};

/** One chip per roster provider, so a provider the panel has never heard of still gets a filter. */
const renderModelProviderFilters = () => {
  const chips = [buildModelProviderFilterChip("all", "All")];
  for (const entry of modelProviderFilterEntries()) chips.push(buildModelProviderFilterChip(entry.id, entry.label));
  modelsProviderFilters.replaceChildren(...chips);
  updateModelProviderFilterChips();
};

const buildModelOption = (entry) => {
  const id = entry.id;
  const option = document.createElement("label");
  option.dataset.modelOption = "";
  option.dataset.modelId = id;
  option.dataset.checked = modelsSelection.has(id) ? "true" : "false";

  const checkbox = document.createElement("input");
  checkbox.type = "checkbox";
  checkbox.dataset.modelToggle = id;
  checkbox.checked = modelsSelection.has(id);

  const body = document.createElement("span");
  body.dataset.modelBody = "";

  const name = document.createElement("span");
  name.dataset.modelName = "";
  name.textContent = id;
  body.append(name);

  const providers = document.createElement("span");
  providers.dataset.modelProviders = "";
  for (const provider of entry.providers ?? []) {
    const badge = document.createElement("span");
    badge.dataset.modelProviderBadge = "";
    badge.textContent = providerLabelFor(provider.id);
    badge.title = (provider.supported_endpoints ?? []).join(", ");
    providers.append(badge);
  }
  if (providers.childElementCount) body.append(providers);

  const facts = [];
  const endpoints = new Set((entry.providers ?? []).flatMap((provider) => provider.supported_endpoints ?? []));
  if (endpoints.has("/v1/decisions")) facts.push("Decisions");
  const contextWindow = modelsPositiveTokenCount(entry.context_window_tokens);
  if (contextWindow) facts.push(`Context ${MODEL_TOKEN_FORMAT.format(contextWindow)}`);
  const reasoning = modelsReasoningFor(entry);
  if (reasoning?.levels?.length) facts.push(`Reasoning ${reasoning.levels.join(", ")}`);
  const created = modelsCreatedSeconds(entry);
  if (created) facts.push(`Added ${MODEL_DATE_FORMAT.format(new Date(created * 1000))}`);
  if (facts.length) {
    const meta = document.createElement("span");
    meta.dataset.modelMeta = "";
    meta.textContent = facts.join(" · ");
    body.append(meta);
  }

  option.append(checkbox, body);
  return option;
};

const renderModelsMessage = (message) => {
  const empty = document.createElement("p");
  empty.dataset.modelEmpty = "";
  empty.textContent = message;
  modelsList.replaceChildren(empty);
};

/** Drop the loaded catalog and both selections, e.g. after the token or target changes. */
const invalidateAdminModels = (message) => {
  modelsLoadId += 1;
  modelsSaving = false;
  modelsCatalog = [];
  modelsCatalogSources = {};
  modelsSelection = new Set();
  modelsSavedSelection = new Set();
  modelsVisibleIds = new Set();
  modelsLoadedAt = 0;
  modelsSaveError = "";
  setModelsWhitelistBadge("unknown", "Not loaded");
  renderModelsMessage(message);
  updateModelsStatus();
};

const modelsCatalogWarning = () => {
  const unconfigured = providerRoster
    .map((entry) => entry.id)
    .filter((id) => {
      const source = modelsCatalogSources?.[id];
      return source?.configured === false && toNumber(source.count) > 0;
    })
    .map((id) => providerLabelFor(id));
  const unavailable = providerRoster
    .map((entry) => entry.id)
    .filter((id) => {
      const source = modelsCatalogSources?.[id];
      if (!source?.status || source.status === "available") return false;
      // A credential-gated provider that the gateway has no key for is absent
      // on purpose; only a configured source that failed to read is a warning.
      return source.configured !== false;
    })
    .map((id) => providerLabelFor(id));
  const warnings = [];
  if (unconfigured.length) {
    warnings.push(
      `Add credentials for ${unconfigured.join(", ")} to enable inference. The discovered models remain listed.`
    );
  }
  if (unavailable.length) {
    warnings.push(
      `${unavailable.join(", ")} could not be read, so those models are missing from this list. Reload before saving a selection.`
    );
  }
  return warnings.join(" ");
};

const modelsMissingWarning = () => {
  const missing = modelsMissingIds();
  if (!missing.length) return "";
  const shown = missing.slice(0, 5).join(", ");
  const rest = missing.length > 5 ? `, and ${formatNumber(missing.length - 5)} more` : "";
  return `${formatNumber(missing.length)} saved model ${
    missing.length === 1 ? "identifier is" : "identifiers are"
  } missing from the catalog: ${shown}${rest}.`;
};

const modelsDefaultModelWarning = () => {
  if (modelsSelection.size === 0 || !defaultsLoaded) return "";
  const defaultModel = defaultsModelSelect.value.trim();
  if (!defaultModel || modelsSelection.has(defaultModel)) return "";
  return `The default model ${defaultModel} is not checked, so it will disappear from /v1/models while this selection is saved.`;
};

/**
 * How current the third-party metadata behind the picker is, in one sentence.
 * The catalog reports enrichment as a source, so the operator sees the upstream
 * size, how many rows it actually filled, and when it was last fetched.
 */
const modelsMetadataStatus = () => {
  const enrichment = modelsCatalogSources?.openrouter;
  const statuses = [];
  if (enrichment && enrichment.configured !== false) {
    const rows = formatNumber(enrichment.count ?? 0);
    const updatedAt = toNumber(enrichment.updated_at_ms);
    if (!updatedAt) statuses.push(`Model metadata: ${rows} models, not fetched yet.`);
    else {
      const minutes = Math.max(0, Math.round((Date.now() - updatedAt) / 60_000));
      const ago = minutes === 0 ? "just now" : minutes === 1 ? "1 minute ago" : `${formatNumber(minutes)} minutes ago`;
      statuses.push(`Model metadata: ${rows} models updated ${ago}.`);
    }
  }
  for (const entry of providerRoster) {
    const source = modelsCatalogSources?.[entry.id];
    if (source?.configured !== false || toNumber(source.count) <= 0) continue;
    const rows = formatNumber(source.count);
    const updatedAt = toNumber(source.updated_at_ms);
    if (!updatedAt) statuses.push(`${entry.label}: ${rows} models; metadata not fetched yet.`);
    else {
      const minutes = Math.max(0, Math.round((Date.now() - updatedAt) / 60_000));
      const ago = minutes === 0 ? "just now" : minutes === 1 ? "1 minute ago" : `${formatNumber(minutes)} minutes ago`;
      statuses.push(`${entry.label}: ${rows} models discovered, updated ${ago}.`);
    }
  }
  return statuses.join(" ");
};

/** Force an upstream metadata fetch, then reload the picker from the result. */
const refreshModelsMetadata = async () => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setModelsWhitelistBadge("bad", "Missing token");
    return;
  }
  modelsMetadataRefreshBtn.disabled = true;
  try {
    const response = await fetch(apiUrl("/admin/models/refresh"), {
      method: "POST",
      headers: { Authorization: `Bearer ${token}` },
    });
    const payload = await response.json().catch(() => null);
    if (!response.ok) {
      toast.error("Metadata refresh failed", { description: payload?.error?.message ?? `HTTP ${response.status}` });
      return;
    }
    if (modelsHasUnsavedChanges() && !globalThis.confirm("Discard the unsaved model selection and reload?")) return;
    await loadModelsWhitelist({ force: true });
    const openrouter = payload?.data?.openrouter;
    const venice = payload?.data?.venice;
    const failedSources = [];
    if (openrouter?.refreshed === false) failedSources.push("OpenRouter");
    if (venice?.refreshed === false) failedSources.push("Venice");
    if (failedSources.length) {
      toast.error("Metadata refresh failed", { description: `${failedSources.join(" and ")} metadata was not refreshed` });
      return;
    }
    const counts = [];
    const codex = payload?.data?.codex;
    if (codex && codex.status !== "refreshed" && codex.status !== "unchanged") {
      toast.error("Metadata refresh failed", { description: `Codex metadata was not refreshed (${codex.status ?? "unknown"})` });
      return;
    }
    if (typeof codex?.models === "number") counts.push(`${formatNumber(codex.models)} Codex models`);
    if (typeof openrouter?.upstream_models === "number") counts.push(`${formatNumber(openrouter.upstream_models)} OpenRouter models`);
    if (typeof venice?.models === "number") counts.push(`${formatNumber(venice.models)} Venice models`);
    const needsCredentials = Object.values(payload?.data ?? {}).some((entry) => entry?.configured === false);
    const description = [
      counts.join(" and "),
      needsCredentials ? "Some discovered models need provider credentials before inference is available." : "",
    ]
      .filter(Boolean)
      .join(" ");
    toast.success("Model metadata refreshed", {
      description: description || undefined,
    });
  } catch {
    toast.error("Metadata refresh failed", { description: "Offline" });
  } finally {
    modelsMetadataRefreshBtn.disabled = false;
  }
};

const updateModelsStatus = () => {
  const total = modelsCatalog.length;
  const selected = modelsSelection.size;
  const visibleCount = modelsVisibleIds.size;
  const visibleChecked = [...modelsVisibleIds].filter((id) => modelsSelection.has(id)).length;
  const unsaved = modelsHasUnsavedChanges();
  const saving = modelsSaving;

  const missing = modelsMissingIds();
  modelsSummary.textContent =
    !modelsLoadedAt && total === 0
      ? "Waiting for the catalog."
      : total === 0
        ? "No models were discovered from the configured providers."
        : selected === 0
          ? `No models checked: the filter is off, so all ${formatNumber(total)} discovered models stay listed.`
          : `${formatNumber(selected)} of ${formatNumber(total)} models checked: only those stay listed.` +
            (missing.length ? ` ${formatNumber(missing.length)} of them are missing from the catalog.` : "") +
            (visibleCount < total ? ` Showing ${formatNumber(visibleCount)}.` : "");

  const metadata = modelsMetadataStatus();
  if (metadata) {
    modelsSummary.textContent += ` ${metadata}`;
  }

  const warnings = [modelsCatalogWarning(), modelsMissingWarning(), modelsDefaultModelWarning()].filter(Boolean);
  modelsWarning.textContent = warnings.join(" ");
  modelsWarning.hidden = warnings.length === 0;

  if (saving) setModelsWhitelistBadge("busy", "Saving...");
  else if (modelsSaveError) setModelsWhitelistBadge("bad", modelsSaveError);
  else if (unsaved) setModelsWhitelistBadge("warning", "Unsaved changes");
  else if (modelsLoadedAt) {
    setModelsWhitelistBadge("ok", selected === 0 ? "No filter" : `${formatNumber(selected)} checked`);
  } else setModelsWhitelistBadge("unknown", "Not loaded");

  updateModelProviderFilterChips();

  modelsCheckAllBtn.disabled = saving || visibleCount === 0 || visibleChecked === visibleCount;
  modelsUncheckAllBtn.disabled = saving || visibleChecked === 0;
  modelsInvertBtn.disabled = saving || visibleCount === 0;
  const scoped = modelsFilterIsActive();
  modelsCheckAllBtn.textContent = scoped
    ? `Check ${formatNumber(visibleCount)} shown`
    : `Check all ${formatNumber(visibleCount)}`;
  modelsUncheckAllBtn.textContent = scoped
    ? `Uncheck ${formatNumber(visibleCount)} shown`
    : `Uncheck all ${formatNumber(visibleCount)}`;
  modelsDiscardBtn.disabled = saving || !unsaved;
  modelsWhitelistSave.disabled = saving || !unsaved;
  modelsDropMissingBtn.disabled = saving || missing.length === 0;
  modelsDropMissingBtn.textContent = missing.length
    ? `Remove ${formatNumber(missing.length)} missing`
    : "Remove missing";
  modelsDropMissingBtn.hidden = missing.length === 0;
};

const renderModelsPicker = () => {
  const visible = modelsVisibleEntries();
  modelsVisibleIds = new Set(visible.map((entry) => entry.id));
  if (!modelsCatalog.length) {
    renderModelsMessage(modelsLoadedAt ? "No models discovered." : "Loading catalog…");
  } else if (!visible.length) {
    renderModelsMessage(
      modelsOnlySelectedInput.checked
        ? "No checked model matches the current filters."
        : "No model matches the current filters."
    );
  } else {
    modelsList.replaceChildren(...visible.map(buildModelOption));
  }
  updateModelsStatus();
};

const applyModelsSelection = (mutate) => {
  modelsSaveError = "";
  mutate(modelsVisibleEntries());
  if (modelsOnlySelectedInput.checked) {
    renderModelsPicker();
    return;
  }
  for (const option of modelsList.querySelectorAll("[data-model-option]")) {
    const id = option.dataset.modelId;
    const checked = typeof id === "string" && modelsSelection.has(id);
    const checkbox = option.querySelector("input[type=checkbox]");
    if (checkbox) checkbox.checked = checked;
    option.dataset.checked = checked ? "true" : "false";
  }
  updateModelsStatus();
};

const loadModelsWhitelist = async (options = {}) => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setModelsWhitelistBadge("bad", "Missing token");
    renderModelsMessage("Sign in to load the model catalog.");
    return;
  }
  // Reopening the tab must not discard a selection the operator has not saved yet.
  if (modelsHasUnsavedChanges() && options.force !== true) {
    setModelsWhitelistBadge("warning", "Unsaved changes");
    return;
  }
  const loadId = ++modelsLoadId;
  if (modelsSaving) {
    modelsSaving = false;
    updateModelsStatus();
  }
  setModelsWhitelistBadge("unknown", modelsLoadedAt ? "Cached · refreshing" : "Loading...");
  // The provider chips and labels come from the roster, so this tab asks for it
  // when the Providers prefetch has not already loaded the shared dictionary.
  if (!providerRoster.length) void loadProviderSelection();
  renderModelProviderFilters();
  try {
    const response = await fetch(apiUrl("/admin/models/catalog"), {
      headers: { Authorization: `Bearer ${token}` },
      cache: "no-store",
    });
    const payload = await response.json().catch(() => null);
    if (loadId !== modelsLoadId) return;
    if (!response.ok || !Array.isArray(payload?.data?.models)) {
      if (modelsLoadedAt) {
        setModelsWhitelistBadge("unknown", "Cached · refresh unavailable");
        return;
      }
      setModelsWhitelistBadge("bad", payload?.error?.message ?? "Failed to load");
      renderModelsMessage(payload?.error?.message ?? "The model catalog could not be loaded.");
      return;
    }
    modelsCatalog = payload.data.models.filter((entry) => typeof entry?.id === "string" && entry.id);
    modelsCatalogSources = payload.data.sources ?? {};
    modelsSavedSelection = modelsSelectionFromIds(payload.data.whitelist?.model_ids);
    modelsSelection = new Set(modelsSavedSelection);
    modelsSaveError = "";
    modelsLoadedAt = Date.now();
    renderModelsPicker();
  } catch (error) {
    if (loadId !== modelsLoadId) return;
    if (modelsLoadedAt) {
      setModelsWhitelistBadge("unknown", "Cached · offline");
      return;
    }
    setModelsWhitelistBadge("bad", "Offline");
    renderModelsMessage("The model catalog could not be loaded.");
    console.error("model catalog load error:", error);
  }
};

const saveModelsWhitelist = async () => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setModelsWhitelistBadge("bad", "Missing token");
    return;
  }
  if (modelsSaving || !modelsHasUnsavedChanges()) return;
  const saveId = modelsLoadId;
  modelsSaving = true;
  modelsSaveError = "";
  updateModelsStatus();
  const submittedIds = modelsSelectedIds();
  try {
    const response = await fetch(apiUrl("/admin/models/whitelist"), {
      method: "POST",
      headers: { "Content-Type": "application/json", Authorization: `Bearer ${token}` },
      body: JSON.stringify({ model_ids: submittedIds }),
    });
    const payload = await response.json().catch(() => null);
    if (saveId !== modelsLoadId) return;
    if (!response.ok) {
      modelsSaving = false;
      modelsSaveError = "Failed to save";
      toast.error("Save failed", { description: payload?.error?.message ?? `HTTP ${response.status}` });
      updateModelsStatus();
      return;
    }
    modelsSaving = false;
    modelsSaveError = "";
    // Only what was sent is saved: a check made while the request was pending
    // must not be recorded as saved when the response omits the stored list.
    modelsSavedSelection = modelsSelectionFromIds(Array.isArray(payload?.model_ids) ? payload.model_ids : submittedIds);
    modelsSelection = modelsSelectionAfterSave(submittedIds);
    modelsLoadedAt = Date.now();
    renderModelsPicker();
    toast.success(
      modelsSavedSelection.size === 0 ? "Filter cleared" : `${formatNumber(modelsSavedSelection.size)} models listed`,
      {
        description:
          modelsSavedSelection.size === 0
            ? "Every discovered model is listed again."
            : "Unchecked models are hidden from the public catalog.",
      }
    );
  } catch (error) {
    if (saveId !== modelsLoadId) return;
    modelsSaving = false;
    modelsSaveError = "Save error";
    toast.error("Save failed", { description: "Offline" });
    updateModelsStatus();
    console.error("model whitelist save error:", error);
  }
};

const discardModelsChanges = () => {
  if (!modelsHasUnsavedChanges()) return;
  modelsSaveError = "";
  modelsSelection = new Set(modelsSavedSelection);
  renderModelsPicker();
  toast.success("Changes discarded");
};

const reloadModelsWhitelist = () => {
  if (modelsHasUnsavedChanges() && !globalThis.confirm("Discard the unsaved model selection and reload?")) return;
  modelsSelection = new Set(modelsSavedSelection);
  void loadModelsWhitelist({ force: true });
};

const readModelsFilterPreference = (key, fallback, allowed) => {
  const stored = storage.get(key);
  return allowed.includes(stored) ? stored : fallback;
};

const storedModelsProviderFilter = storage.get(MODEL_PROVIDER_STORAGE_KEY);
modelsProviderFilter =
  typeof storedModelsProviderFilter === "string" && storedModelsProviderFilter ? storedModelsProviderFilter : "all";
modelsSortSelect.value = readModelsFilterPreference(MODEL_SORT_STORAGE_KEY, "id", ["id", "created"]);
modelsOnlySelectedInput.checked = storage.get(MODEL_ONLY_SELECTED_STORAGE_KEY) === "1";

// The chips are rendered from the loaded roster, so the click is delegated to
// the container: a chip added by a later load works without re-binding.
modelsProviderFilters.addEventListener("click", (event) => {
  const button = event.target.closest?.("[data-model-provider]");
  if (!button) return;
  modelsProviderFilter = button.dataset.modelProvider ?? "all";
  storage.set(MODEL_PROVIDER_STORAGE_KEY, modelsProviderFilter);
  renderModelsPicker();
});

modelsSearchInput.addEventListener("input", renderModelsPicker);
modelsSortSelect.addEventListener("change", () => {
  storage.set(MODEL_SORT_STORAGE_KEY, modelsSortSelect.value);
  renderModelsPicker();
});
modelsOnlySelectedInput.addEventListener("change", () => {
  storage.set(MODEL_ONLY_SELECTED_STORAGE_KEY, modelsOnlySelectedInput.checked ? "1" : "0");
  renderModelsPicker();
});

modelsList.addEventListener("change", (event) => {
  const checkbox = event.target;
  if (!(checkbox instanceof HTMLInputElement) || checkbox.type !== "checkbox") return;
  const id = checkbox.dataset.modelToggle;
  if (!id) return;
  modelsSaveError = "";
  if (checkbox.checked) modelsSelection.add(id);
  else modelsSelection.delete(id);
  const option = checkbox.closest("[data-model-option]");
  if (option) option.dataset.checked = checkbox.checked ? "true" : "false";
  if (modelsOnlySelectedInput.checked) renderModelsPicker();
  else updateModelsStatus();
});

modelsCheckAllBtn.addEventListener("click", () => {
  applyModelsSelection((visible) => {
    for (const entry of visible) modelsSelection.add(entry.id);
  });
});

modelsUncheckAllBtn.addEventListener("click", () => {
  applyModelsSelection((visible) => {
    for (const entry of visible) modelsSelection.delete(entry.id);
  });
});

modelsInvertBtn.addEventListener("click", () => {
  applyModelsSelection((visible) => {
    for (const entry of visible) {
      if (modelsSelection.has(entry.id)) modelsSelection.delete(entry.id);
      else modelsSelection.add(entry.id);
    }
  });
});

modelsDropMissingBtn.addEventListener("click", () => {
  const missing = modelsMissingIds();
  if (!missing.length) return;
  for (const id of missing) modelsSelection.delete(id);
  modelsSaveError = "";
  renderModelsPicker();
  toast.success(
    `Removed ${formatNumber(missing.length)} missing ${missing.length === 1 ? "identifier" : "identifiers"}`
  );
});

modelsDiscardBtn.addEventListener("click", discardModelsChanges);
modelsReloadBtn.addEventListener("click", reloadModelsWhitelist);
modelsMetadataRefreshBtn.addEventListener("click", () => {
  void refreshModelsMetadata();
});
modelsWhitelistSave.addEventListener("click", () => {
  void saveModelsWhitelist();
});

// ── Provider selection picker ────────────────────────────────────────────────
// The model picker chooses which models stay listed; this panel chooses which
// upstream providers the gateway may dispatch to at all. The waterfall order is
// fixed, so the rendered ladder is presentation only: checking a provider never
// promotes it, and unchecking one removes its tier.
const PROVIDER_SORT_STORAGE_KEY = "uos_ai.admin.providers_sort";
const PROVIDER_TIER_STORAGE_KEY = "uos_ai.admin.providers_tier";
const PROVIDER_ONLY_ACTIVE_STORAGE_KEY = "uos_ai.admin.providers_only_active";

/** The staged selection and the saved one; the roster itself comes from the API. */
let providerSelection = new Set();
let providersSavedSelection = new Set();
let providersSavedFilterActive = false;
let providerTierFilter = "all";
let providersVisibleIds = new Set();
let providerSelectionLoadedAt = 0;
let providerSelectionLoadId = 0;
let providerSelectionContextId = 0;
let providerSelectionSaving = false;
let providerSelectionSaveError = "";

// A refresh must not commit its server selection after the picker is edited.
const markProviderSelectionEdited = () => {
  providerSelectionLoadId += 1;
};

const setProvidersSelectionBadge = (state, text) => setBadge(providersSelectionBadge, state, text);

const providerRosterEntry = (id) => providerRoster.find((entry) => entry.id === id) ?? null;

const providersRosterIds = () => providerRoster.map((entry) => entry.id);
const providersSelectableIds = () => providerRoster.filter((entry) => entry.selectable !== false).map((entry) => entry.id);

/** One tier chip per tier the payload lists, plus the unfiltered "all" chip. */
const buildProviderTierFilterChip = (id, label) => {
  const button = document.createElement("button");
  button.id = `providers-selection-tier-${id}`;
  button.type = "button";
  button.dataset.providerTier = id;
  button.setAttribute("aria-pressed", id === providerTierFilter ? "true" : "false");
  const count = document.createElement("span");
  count.dataset.providerFilterCount = "";
  count.textContent = "0";
  button.append(label, " ", count);
  return button;
};

const updateProviderTierFilterChips = () => {
  const counts = providersTierCounts();
  for (const button of providersTierFilters.querySelectorAll("[data-provider-tier]")) {
    const tier = button.dataset.providerTier;
    const count = counts.get(tier) ?? 0;
    button.setAttribute("aria-pressed", tier === providerTierFilter ? "true" : "false");
    button.disabled = tier !== "all" && count === 0;
    const countElement = button.querySelector("[data-provider-filter-count]");
    if (countElement) countElement.textContent = formatNumber(count);
  }
};

const renderProviderTierFilters = () => {
  const chips = [buildProviderTierFilterChip("all", "All")];
  for (const tier of providerTiers) chips.push(buildProviderTierFilterChip(tier.id, providerTierLabelFor(tier.id)));
  providersTierFilters.replaceChildren(...chips);
  updateProviderTierFilterChips();
};

/** One configured subscription, merged from the provider roster and the unified account view. */
const providersSubscriptionsFor = (entry) => {
  const providerId = typeof entry?.id === "string" ? entry.id : "";
  const provider = subscriptionProviderData(providerId);
  const unifiedLoaded = provider !== null && typeof provider === "object" && Array.isArray(provider.accounts);
  const liveIds = unifiedLoaded
    ? new Set(
        provider.accounts
          .filter((account) => account && typeof account === "object" && typeof account.selection_id === "string")
          .map((account) => account.selection_id)
      )
    : null;
  const records = new Map();
  for (const subscription of Array.isArray(entry?.subscriptions) ? entry.subscriptions : []) {
    if (typeof subscription?.id !== "string" || !subscription.id) continue;
    if (liveIds && !liveIds.has(subscription.id)) continue;
    records.set(subscription.id, { ...subscription });
  }
  for (const account of subscriptionAccounts(providerId)) {
    if (typeof account.selection_id !== "string" || !account.selection_id) continue;
    const previous = records.get(account.selection_id) ?? {};
    records.set(account.selection_id, {
      ...previous,
      id: account.selection_id,
      label: account.label || previous.label || account.selection_id,
      state: account.state,
      active: account.active,
    });
  }
  return [...records.values()];
};

const providerSubscriptions = (providerId = "codex") => providersSubscriptionsFor(providerRosterEntry(providerId));

const isProviderChecked = (providerId, selection = providerSelection) =>
  selection.has(providerId) || providerSubscriptions(providerId).some((subscription) => selection.has(subscription.id));

const providerSubscriptionSelection = (providerId, selection = providerSelection) => {
  const subscriptions = providerSubscriptions(providerId);
  const all = selection.has(providerId);
  const selected = all
    ? subscriptions.length
    : subscriptions.filter((subscription) => selection.has(subscription.id)).length;
  return { subscriptions, selected, total: subscriptions.length, all };
};

const providerCodexSelection = () => providerSubscriptionSelection("codex");

/** Staged ids that the loaded roster no longer describes: retired providers, gone subscriptions. */
const providersMissingSelectionIds = () => {
  const known = new Set([
    ...providersRosterIds(),
    ...SUBSCRIPTION_PROVIDERS.flatMap((provider) =>
      providerSubscriptions(provider.id).map((subscription) => subscription.id)
    ),
  ]);
  return [...providerSelection].filter((id) => !known.has(id)).sort();
};

/**
 * An empty saved selection is the documented "no filter" state, so the console
 * checks the selectable providers. Save still requires a selectable provider
 * because an empty list allows every provider through the filter.
 */
const providersEffectiveSelection = (providerIds) => new Set(providerIds.length ? providerIds : providersSelectableIds());

const providersSelectionFromIds = (ids) =>
  providersEffectiveSelection(Array.isArray(ids) ? ids.filter((id) => typeof id === "string" && id) : []);

const providersHasUnsavedChanges = () =>
  providerSelection.size !== providersSavedSelection.size ||
  [...providerSelection].some((id) => !providersSavedSelection.has(id));

const providersSelectionIsEmpty = () => providerSelection.size === 0;

const providersHasActiveTier = () => providersSelectableIds().some((id) => isProviderChecked(id));

/**
 * Selected ids in roster order, then the narrowed subscriptions, then staged
 * ids the roster no longer describes. An empty list clears the filter, so only
 * collapse to it when every provider is checked and there are no setup blocks.
 * A removed account id stays staged until the shared account list's explicit
 * removal action, so it is never silently dropped from an untouched save. An
 * umbrella covers every configured subscription, so a stale account beside its
 * provider is not sent, exactly as the API would absorb it.
 */
const providersSelectedIds = () => {
  // An empty list clears the filter, so preserve a deliberate restriction.
  if (
    providersSelectionIsEmpty() ||
    providerRoster.every(
      (entry) => entry.selectable !== false && !providerIntegrationUnavailable(entry) && providerSelection.has(entry.id)
    )
  ) return [];
  const selected = providersRosterIds().filter((id) => providerSelection.has(id));
  const umbrellas = new Set(SUBSCRIPTION_PROVIDERS.map((provider) => provider.id).filter((id) => providerSelection.has(id)));
  for (const provider of SUBSCRIPTION_PROVIDERS) {
    if (umbrellas.has(provider.id)) continue;
    for (const subscription of providerSubscriptions(provider.id)) {
      if (providerSelection.has(subscription.id)) selected.push(subscription.id);
    }
  }
  // Missing subscription ids stay staged until the account list's explicit
  // "Remove from selection" action. Unknown non-subscription ids are preserved too.
  for (const id of providersMissingSelectionIds()) {
    const providerId = subscriptionSelectionIdProvider(id);
    if (providerId && umbrellas.has(providerId)) continue;
    selected.push(id);
  }
  return selected;
};

const providersTierCounts = () => {
  const counts = new Map([["all", providerRoster.length], ...providerTiers.map((tier) => [tier.id, 0])]);
  for (const entry of providerRoster) counts.set(entry.tier, (counts.get(entry.tier) ?? 0) + 1);
  return counts;
};

const providersEntryMatchesQuery = (entry, query) => {
  if (!query) return true;
  return (
    entry.id.toLowerCase().includes(query) ||
    entry.label.toLowerCase().includes(query) ||
    providerTierLabelFor(entry.tier).toLowerCase().includes(query) ||
    String(entry.model_count ?? 0).includes(query) ||
    entry.detail.toLowerCase().includes(query) ||
    providersSubscriptionsFor(entry).some((subscription) =>
      String(subscription.label ?? "")
        .toLowerCase()
        .includes(query)
    )
  );
};

const providersFilterIsActive = () =>
  providerTierFilter !== "all" || providersOnlyActiveInput.checked || providersSearchInput.value.trim().length > 0;

/** Roster entries passing the search, tier, and active-only filters, in the selected order. */
const providersVisibleEntries = () => {
  const query = providersSearchInput.value.trim().toLowerCase();
  const onlyActive = providersOnlyActiveInput.checked;
  const visible = providerRoster.filter((entry) => {
    if (providerTierFilter !== "all" && entry.tier !== providerTierFilter) return false;
    if (onlyActive && (entry.selectable === false || !isProviderChecked(entry.id))) return false;
    return providersEntryMatchesQuery(entry, query);
  });
  if (providersSortSelect.value === "models") {
    return visible.sort(
      (left, right) => Number(right.model_count ?? 0) - Number(left.model_count ?? 0) || left.id.localeCompare(right.id)
    );
  }
  if (providersSortSelect.value === "id") {
    return visible.sort((left, right) => left.label.localeCompare(right.label) || left.id.localeCompare(right.id));
  }
  const rosterIds = providersRosterIds();
  return visible.sort((left, right) => rosterIds.indexOf(left.id) - rosterIds.indexOf(right.id));
};

/**
 * Provider health for one roster row, read through the row's own `health_key`
 * so the panel keeps no mapping of its own. The snapshot reports the OpenLux
 * tier under its upstream name, and the row says so.
 */
const providerHealthFor = (entry) => {
  const key = entry?.health_key;
  const health = typeof key === "string" && key ? latestProviderHealth?.[key] : null;
  if (!health || typeof health !== "object") return null;
  const state = typeof health.state === "string" ? health.state : health.health?.state;
  return {
    state: typeof state === "string" ? state : null,
    configured: health.configured !== false,
    accountCount: typeof health.account_count === "number" ? health.account_count : null,
  };
};

const providerRoutingText = (id, checked) => {
  if (checked !== isProviderChecked(id, providersSavedSelection))
    return checked ? "Enable routing on save" : "Disable routing on save";
  return checked ? "Routing enabled" : "Routing disabled";
};

const buildProviderOption = (entry) => {
  const id = entry.id;
  const subscriptions = providerSubscriptionSelection(id);
  const checked = subscriptions.total > 0 ? subscriptions.all || subscriptions.selected > 0 : providerSelection.has(id);
  const partial = subscriptions.total > 0 && !subscriptions.all && subscriptions.selected > 0;
  const option = document.createElement("label");
  option.dataset.providerOption = "";
  option.dataset.providerId = id;
  option.dataset.checked = checked ? "true" : "false";
  option.dataset.providerPartial = partial ? "true" : "false";

  const checkbox = document.createElement("input");
  checkbox.type = "checkbox";
  if (entry.selectable === false && !providersSavedSelection.has(id)) {
    checkbox.disabled = true;
    option.dataset.providerInfo = "true";
  } else {
    checkbox.dataset.providerToggle = id;
  }
  checkbox.checked = checked;
  checkbox.indeterminate = partial;

  const body = document.createElement("span");
  body.dataset.providerBody = "";

  const name = document.createElement("span");
  name.dataset.providerName = "";
  name.textContent = entry.label;
  body.append(name);

  const badges = document.createElement("span");
  badges.dataset.providerBadges = "";
  const tier = document.createElement("span");
  tier.dataset.providerTierBadge = entry.tier;
  tier.textContent = entry.tier_label ?? providerTierLabelFor(entry.tier);
  badges.append(tier);
  const showCatalog = entry.selectable !== false && !providerIntegrationUnavailable(entry);
  const health = showCatalog ? providerHealthFor(entry) : null;
  if (health) {
    const healthBadge = document.createElement("span");
    healthBadge.dataset.providerHealthBadge = health.state ?? "unknown";
    const healthLabel = health.state ? providerStateLabel(health) : "unknown";
    healthBadge.textContent =
      health.configured === false
        ? "Not configured"
        : `${healthLabel.charAt(0).toUpperCase()}${healthLabel.slice(1)}`;
    badges.append(healthBadge);
  }
  body.append(badges);

  const detail = document.createElement("span");
  detail.dataset.providerDetail = "";
  detail.textContent = entry.detail;
  body.append(detail);

  const excluded = entry.setup_status === "configured" && !isProviderChecked(id, providersSavedSelection);
  const facts = [];
  if (entry.setup_status === "follower") facts.push("Gateway integration off on this follower");
  else if (entry.setup_status === "unconfigured") facts.push(entry.reason || "No Gemini subscription account configured");
  else if (entry.setup_status === "configured") facts.push("Antigravity subscription configured");
  if (showCatalog && !excluded) {
    facts.push(`${formatNumber(Number(entry.model_count ?? 0))} catalog models`, ...(entry.endpoints ?? []));
    if (entry.status && entry.status !== "available") facts.push("Catalog unavailable");
  }
  if (subscriptions.total) {
    facts.push(
      subscriptions.all
        ? `${formatNumber(subscriptions.total)} subscriptions`
        : `${formatNumber(subscriptions.selected)} of ${formatNumber(subscriptions.total)} subscriptions`
    );
  } else if (health?.accountCount) facts.push(`${formatNumber(health.accountCount)} accounts`);
  const meta = document.createElement("span");
  meta.dataset.providerMeta = "";
  if (entry.setup_status) {
    const routing = document.createElement("span");
    routing.dataset.providerRouting = "";
    routing.textContent = providerRoutingText(id, checked);
    meta.append(routing, " · ");
  }
  meta.append(facts.join(" · "));
  body.append(meta);

  option.append(checkbox, body);
  return option;
};

const buildProviderEntry = (entry) => {
  const container = document.createElement("div");
  container.dataset.providerEntry = "";
  container.dataset.providerId = entry.id;
  container.append(buildProviderOption(entry));
  return container;
};

const renderProvidersMessage = (message) => {
  const empty = document.createElement("p");
  empty.dataset.providerEmpty = "";
  empty.textContent = message;
  providersList.replaceChildren(empty);
};

/** Drop the loaded roster and both selections, e.g. after the token or target changes. */
const invalidateProviderSelection = (message) => {
  providerSelectionContextId += 1;
  providerSelectionLoadId += 1;
  providerSelectionSaving = false;
  providerRoster = [];
  providerTiers = [];
  providerSelection = new Set();
  providersSavedSelection = new Set();
  providersSavedFilterActive = false;
  providersVisibleIds = new Set();
  providerSelectionLoadedAt = 0;
  providerSelectionSaveError = "";
  latestSubscriptions = null;
  latestClaudeAdminState = null;
  subscriptionsLoadedAt = 0;
  subscriptionsError = "Sign in to load subscription accounts.";
  subscriptionsController?.abort();
  subscriptionsController = null;
  subscriptionsLoading = false;
  subscriptionsLoadId += 1;
  claudeAdminLoadId += 1;
  claudeAdminLoading = false;
  subscriptionAddOpen.clear();
  claudeAccessDirty = false;
  claudeAccessDraft = "";
  claudeAccessOpen = false;
  renderAccessSubscriptions();
  renderSubscriptionManagement();
  setProvidersSelectionBadge("unknown", "Not loaded");
  renderProvidersMessage(message);
  renderModelProviderFilters();
  renderProviderTierFilters();
  updateProvidersStatus();
};

const providersEmptyWarning = () =>
  providerRoster.length && providersSelectionIsEmpty()
    ? "Nothing is checked. Saving an empty selection removes the filter and allows every configured provider."
    : "";

const providersRoutingWarnings = () => {
  const warnings = [];
  if (providersSelectionIsEmpty()) return warnings;
  const codex = providerCodexSelection();
  if (!providerSelection.has("codex") && codex.total && codex.selected > 0) {
    warnings.push(
      `Only ${formatNumber(codex.selected)} of ${formatNumber(
        codex.total
      )} Codex subscriptions are enabled; the rest stay unused.`
    );
  }
  if (!isProviderChecked("codex")) {
    warnings.push("Codex is off, so its subscription capacity is unused.");
  }
  if (!isProviderChecked("surplus") && !isProviderChecked("openlux")) {
    warnings.push("Both paid tiers are off, so no paid fallback is available after subscriptions are exhausted.");
  }
  return warnings;
};

const providersHealthWarning = () => {
  const missing = providerRoster.filter(
    (entry) =>
      entry.selectable !== false &&
      !providerIntegrationUnavailable(entry) &&
      isProviderChecked(entry.id) &&
      providerHealthFor(entry)?.configured === false &&
      !(SUBSCRIPTION_PROVIDER_BY_ID.has(entry.id) && providerSubscriptions(entry.id).length === 0)
  );
  if (!missing.length) return "";
  const labels = missing.map((entry) => entry.label ?? entry.id);
  return `${labels.join(", ")} ${
    labels.length === 1 ? "is" : "are"
  } enabled without credentials. Requests to ${
    labels.length === 1 ? "it" : "them"
  } will fail until a key is added.`;
};

const updateProvidersStatus = () => {
  const selectableIds = providersSelectableIds();
  const total = selectableIds.length;
  const selected = selectableIds.filter((id) => isProviderChecked(id)).length;
  const visibleCount = providersVisibleIds.size;
  const visibleSelectableIds = selectableIds.filter((id) => providersVisibleIds.has(id));
  const visibleSelectableCount = visibleSelectableIds.length;
  // A narrowed Codex tier stores subscription ids, not `codex`, so its row is
  // checked without being full: Uncheck shown counts every checked row, while
  // Check shown stays enabled until each shown row is fully selected.
  const visibleChecked = visibleSelectableIds.filter((id) => isProviderChecked(id)).length;
  const visibleFull = visibleSelectableIds.filter((id) => providerSelection.has(id)).length;
  const unsaved = providersHasUnsavedChanges();
  const saving = providerSelectionSaving;
  const filterActive = unsaved ? providersSelectedIds().length > 0 : providersSavedFilterActive;

  const codex = providerCodexSelection();
  // Include a narrowed Codex tier with the selected subscription count.
  const allowedLabels = selectableIds
    .filter((id) => isProviderChecked(id))
    .map((id) => {
      const label = providerRosterEntry(id)?.label ?? id;
      if (id !== "codex" || !codex.total || codex.all) return label;
      return `${label} (${formatNumber(codex.selected)} of ${formatNumber(codex.total)} subscriptions)`;
    });
  if (!providerSelectionLoadedAt && total === 0) {
    providersSummary.textContent = "Waiting for the provider roster.";
  } else if (selected === 0) {
    providersSummary.textContent = "Nothing checked. Select the providers the gateway may use.";
  } else if (!filterActive) {
    providersSummary.textContent = "No provider filter is saved. Any configured provider may be used.";
  } else {
    const allowedList = allowedLabels.length ? ` · ${allowedLabels.join(", ")}` : "";
    providersSummary.textContent =
      `${formatNumber(allowedLabels.length)} of ${formatNumber(total)} providers allowed${allowedList}.` +
      (visibleCount < providerRoster.length ? ` Showing ${formatNumber(visibleCount)}.` : "");
  }

  const warnings = [providersEmptyWarning(), ...providersRoutingWarnings(), providersHealthWarning()].filter(Boolean);
  providersWarning.textContent = warnings.join(" ");
  providersWarning.hidden = warnings.length === 0;

  if (saving) setProvidersSelectionBadge("busy", "Saving...");
  else if (providerSelectionSaveError) setProvidersSelectionBadge("bad", providerSelectionSaveError);
  else if (unsaved) setProvidersSelectionBadge("warning", "Unsaved changes");
  else if (providerSelectionLoadedAt) {
    const allowedTiers = selectableIds.filter((id) => isProviderChecked(id, providersSavedSelection)).length;
    setProvidersSelectionBadge("ok", filterActive ? `${formatNumber(allowedTiers)} allowed` : "No filter");
  } else setProvidersSelectionBadge("unknown", "Not loaded");

  updateProviderTierFilterChips();

  providersCheckAllBtn.disabled = saving || visibleSelectableCount === 0 || visibleFull === visibleSelectableCount;
  providersUncheckAllBtn.disabled = saving || visibleChecked === 0;
  providersInvertBtn.disabled = saving || visibleSelectableCount === 0;
  const scoped = providersFilterIsActive();
  providersCheckAllBtn.textContent = scoped
    ? `Check ${formatNumber(visibleSelectableCount)} shown`
    : `Check all ${formatNumber(visibleSelectableCount)}`;
  providersUncheckAllBtn.textContent = scoped
    ? `Uncheck ${formatNumber(visibleSelectableCount)} shown`
    : `Uncheck all ${formatNumber(visibleSelectableCount)}`;
  providersDropMissingBtn.disabled = true;
  providersDropMissingBtn.textContent = "Remove missing";
  // Removed accounts are surfaced only by the subscription account list.
  providersDropMissingBtn.hidden = true;
  providersDiscardBtn.disabled = saving || !unsaved;
  // Empty lists clear the filter, so require at least one live roster tier.
  providersSelectionSave.disabled = saving || !unsaved || !providersHasActiveTier();
};

const renderProvidersPicker = () => {
  const visible = providersVisibleEntries();
  providersVisibleIds = new Set(visible.map((entry) => entry.id));
  if (!providerRoster.length) {
    renderProvidersMessage(providerSelectionLoadedAt ? "No providers were returned." : "Loading providers…");
  } else if (!visible.length) {
    renderProvidersMessage(
      providersOnlyActiveInput.checked
        ? "No checked provider matches the current filters."
        : "No provider matches the current filters."
    );
  } else {
    providersList.replaceChildren(...visible.map(buildProviderEntry));
  }
  updateProvidersStatus();
};

const applyProvidersSelection = (mutate) => {
  markProviderSelectionEdited();
  providerSelectionSaveError = "";
  mutate(providersVisibleEntries());
  if (providersOnlyActiveInput.checked) {
    renderProvidersPicker();
    return;
  }
  for (const entry of providersList.querySelectorAll("[data-provider-entry]")) {
    const id = entry.dataset.providerId;
    const subscriptions = typeof id === "string" ? providerSubscriptionSelection(id) : null;
    const checked =
      subscriptions && subscriptions.total > 0
        ? subscriptions.all || subscriptions.selected > 0
        : typeof id === "string" && providerSelection.has(id);
    const partial = Boolean(subscriptions && subscriptions.total > 0 && !subscriptions.all && subscriptions.selected > 0);
    const option = entry.querySelector("[data-provider-option]");
    const checkbox = option?.querySelector("input[type=checkbox]");
    if (checkbox) {
      checkbox.checked = checked;
      checkbox.indeterminate = partial;
    }
    if (option) {
      option.dataset.checked = checked ? "true" : "false";
      option.dataset.providerPartial = partial ? "true" : "false";
      const routing = option.querySelector("[data-provider-routing]");
      if (routing) routing.textContent = providerRoutingText(id, checked);
    }
  }
  updateProvidersStatus();
  renderSubscriptionManagement();
};

const loadProviderSelection = async (options = {}) => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setProvidersSelectionBadge("bad", "Missing token");
    renderProvidersMessage("Sign in to load the provider roster.");
    return false;
  }
  // Reopening the tab must not discard a selection the operator has not saved yet.
  if (providersHasUnsavedChanges() && options.force !== true) {
    setProvidersSelectionBadge("warning", "Unsaved changes");
    return true;
  }
  const loadId = ++providerSelectionLoadId;
  setProvidersSelectionBadge("unknown", providerSelectionLoadedAt ? "Cached · refreshing" : "Loading...");
  try {
    const response = await fetch(apiUrl("/admin/providers/selection"), {
      headers: { Authorization: `Bearer ${token}` },
      cache: "no-store",
    });
    const payload = await response.json().catch(() => null);
    if (loadId !== providerSelectionLoadId) return false;
    if (!response.ok || !Array.isArray(payload?.data?.providers)) {
      if (providerSelectionLoadedAt) {
        setProvidersSelectionBadge("unknown", "Cached · refresh unavailable");
        return true;
      }
      setProvidersSelectionBadge("bad", payload?.error?.message ?? "Failed to load");
      renderProvidersMessage(payload?.error?.message ?? "The provider roster could not be loaded.");
      return false;
    }
    providerRoster = payload.data.providers.filter((entry) => typeof entry?.id === "string" && entry.id);
    providerTiers = Array.isArray(payload.data.tiers)
      ? payload.data.tiers.filter((tier) => typeof tier?.id === "string" && tier.id)
      : [];
    // A filter the roster no longer lists would hide every row with no chip lit
    // to explain it, so it falls back to the unfiltered state.
    if (modelsProviderFilter !== "all" && !modelProviderFilterEntries().some((entry) => entry.id === modelsProviderFilter)) {
      modelsProviderFilter = "all";
      storage.set(MODEL_PROVIDER_STORAGE_KEY, "all");
    }
    if (providerTierFilter !== "all" && !providerTiers.some((tier) => tier.id === providerTierFilter)) {
      providerTierFilter = "all";
      storage.set(PROVIDER_TIER_STORAGE_KEY, "all");
    }
    providersSavedSelection = providersSelectionFromIds(payload.data.selection?.provider_ids);
    providersSavedFilterActive = payload.data.filter_active === true;
    providerSelection = new Set(providersSavedSelection);
    providerSelectionSaveError = "";
    providerSelectionLoadedAt = Date.now();
    renderModelProviderFilters();
    renderProviderTierFilters();
    renderProvidersPicker();
    renderSubscriptionManagement();
    renderModelsPicker();
    return true;
  } catch (error) {
    if (loadId !== providerSelectionLoadId) return false;
    if (providerSelectionLoadedAt) {
      setProvidersSelectionBadge("unknown", "Cached · offline");
      return true;
    }
    setProvidersSelectionBadge("bad", "Offline");
    renderProvidersMessage("The provider roster could not be loaded.");
    console.error("provider selection load error:", error);
    return false;
  }
};

const saveProviderSelection = async (options = {}) => {
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setProvidersSelectionBadge("bad", "Missing token");
    return;
  }
  if (providerSelectionSaving || !providersHasUnsavedChanges() || (!providersHasActiveTier() && options.allowClear !== true))
    return;
  const saveContextId = providerSelectionContextId;
  const submittedSelection = new Set(providerSelection);
  const submittedIds = providersSelectedIds();
  providerSelectionSaving = true;
  providerSelectionSaveError = "";
  updateProvidersStatus();
  try {
    const response = await fetch(apiUrl("/admin/providers/selection"), {
      method: "POST",
      headers: { "Content-Type": "application/json", Authorization: `Bearer ${token}` },
      body: JSON.stringify({ provider_ids: submittedIds }),
    });
    const payload = await response.json().catch(() => null);
    if (saveContextId !== providerSelectionContextId) return;
    if (!response.ok) {
      providerSelectionSaving = false;
      providerSelectionSaveError = "Failed to save";
      toast.error("Save failed", { description: payload?.error?.message ?? `HTTP ${response.status}` });
      updateProvidersStatus();
      return;
    }
    providerSelectionSaving = false;
    providerSelectionSaveError = "";
    const savedIds = Array.isArray(payload?.provider_ids) ? payload.provider_ids : submittedIds;
    providersSavedSelection = providersSelectionFromIds(savedIds);
    providersSavedFilterActive = savedIds.length > 0;
    const allowedTiers = providersSelectableIds().filter((id) => isProviderChecked(id, providersSavedSelection)).length;
    // Replay later checkbox edits on the saved set, not on the serialized ids:
    // all checked providers serialize to [], and Codex subscriptions share an umbrella.
    const nextSelection = new Set(providersSavedSelection);
    for (const id of submittedSelection) {
      if (!providerSelection.has(id)) nextSelection.delete(id);
    }
    for (const id of providerSelection) {
      if (!submittedSelection.has(id)) nextSelection.add(id);
    }
    providerSelection = nextSelection;
    providerSelectionLoadedAt = Date.now();
    renderProvidersPicker();
    renderSubscriptionManagement();
    toast.success(
      savedIds.length === 0
        ? "Filter cleared"
        : `${formatNumber(allowedTiers)} provider${allowedTiers === 1 ? "" : "s"} allowed`,
      {
        description:
          savedIds.length === 0
            ? "The routing filter allows all providers."
            : "Routing, model listings, and the Codex catalog now skip the unchecked providers.",
      }
    );
  } catch (error) {
    if (saveContextId !== providerSelectionContextId) return;
    providerSelectionSaving = false;
    providerSelectionSaveError = "Save error";
    toast.error("Save failed", { description: "Offline" });
    updateProvidersStatus();
    console.error("provider selection save error:", error);
  }
};

const discardProviderChanges = () => {
  if (!providersHasUnsavedChanges()) return;
  markProviderSelectionEdited();
  providerSelectionSaveError = "";
  providerSelection = new Set(providersSavedSelection);
  renderProvidersPicker();
  renderSubscriptionManagement();
  toast.success("Changes discarded");
};

const reloadProviderSelection = () => {
  if (providersHasUnsavedChanges() && !globalThis.confirm("Discard the unsaved provider selection and reload?")) return;
  providerSelection = new Set(providersSavedSelection);
  void loadProviderSelection({ force: true });
};

const storedProviderTierFilter = storage.get(PROVIDER_TIER_STORAGE_KEY);
providerTierFilter =
  typeof storedProviderTierFilter === "string" && storedProviderTierFilter ? storedProviderTierFilter : "all";
providersSortSelect.value = readModelsFilterPreference(PROVIDER_SORT_STORAGE_KEY, "roster", ["roster", "models", "id"]);
providersOnlyActiveInput.checked = storage.get(PROVIDER_ONLY_ACTIVE_STORAGE_KEY) === "1";

// Tier chips are rendered from the payload, so the click is delegated to the
// container and a chip from a later load needs no re-binding.
providersTierFilters.addEventListener("click", (event) => {
  const button = event.target.closest?.("[data-provider-tier]");
  if (!button) return;
  providerTierFilter = button.dataset.providerTier ?? "all";
  storage.set(PROVIDER_TIER_STORAGE_KEY, providerTierFilter);
  renderProvidersPicker();
});

providersSearchInput.addEventListener("input", renderProvidersPicker);
providersSortSelect.addEventListener("change", () => {
  storage.set(PROVIDER_SORT_STORAGE_KEY, providersSortSelect.value);
  renderProvidersPicker();
});
providersOnlyActiveInput.addEventListener("change", () => {
  storage.set(PROVIDER_ONLY_ACTIVE_STORAGE_KEY, providersOnlyActiveInput.checked ? "1" : "0");
  renderProvidersPicker();
});

/** A provider id is the umbrella for all its live account ids; the two shapes never coexist. */
const setProviderChecked = (providerId, checked) => {
  if (providerRosterEntry(providerId)?.selectable === false && !providersSavedSelection.has(providerId)) return;
  const submissions = providerSubscriptions(providerId);
  for (const subscription of submissions) providerSelection.delete(subscription.id);
  if (checked) {
    providerSelection.add(providerId);
    return;
  }
  providerSelection.delete(providerId);
  for (const id of providerSelection) {
    if (subscriptionSelectionIdProvider(id) === providerId) providerSelection.delete(id);
  }
};

/** Narrowing to one subscription expands the umbrella, then drops that account. */
const setSubscriptionChecked = (subscriptionId, checked) => {
  const providerId = subscriptionSelectionIdProvider(subscriptionId);
  if (!providerId) return;
  const subscriptions = providerSubscriptions(providerId);
  const all = providerSelection.has(providerId);
  if (!checked) {
    if (all) {
      providerSelection.delete(providerId);
      for (const subscription of subscriptions) {
        if (subscription.id !== subscriptionId) providerSelection.add(subscription.id);
      }
      return;
    }
    providerSelection.delete(subscriptionId);
    return;
  }
  if (all) return;
  providerSelection.add(subscriptionId);
  if (subscriptions.length > 0 && subscriptions.every((subscription) => providerSelection.has(subscription.id))) {
    for (const subscription of subscriptions) providerSelection.delete(subscription.id);
    providerSelection.add(providerId);
  }
};

providersList.addEventListener("change", (event) => {
  const checkbox = event.target;
  if (!(checkbox instanceof HTMLInputElement) || checkbox.type !== "checkbox") return;
  const id = checkbox.dataset.providerToggle;
  if (!id) return;
  providerSelectionSaveError = "";
  setProviderChecked(id, checkbox.checked);
  if (providersOnlyActiveInput.checked) {
    markProviderSelectionEdited();
    renderProvidersPicker();
  } else {
    applyProvidersSelection(() => {});
  }
});

providersCheckAllBtn.addEventListener("click", () => {
  applyProvidersSelection((visible) => {
    for (const entry of visible) if (entry.selectable !== false) setProviderChecked(entry.id, true);
  });
});

providersUncheckAllBtn.addEventListener("click", () => {
  applyProvidersSelection((visible) => {
    for (const entry of visible) if (entry.selectable !== false) setProviderChecked(entry.id, false);
  });
});

providersInvertBtn.addEventListener("click", () => {
  applyProvidersSelection((visible) => {
    for (const entry of visible) {
      if (entry.selectable !== false) setProviderChecked(entry.id, !isProviderChecked(entry.id));
    }
  });
});

providersDropMissingBtn.addEventListener("click", () => {
  const missing = providersMissingSelectionIds();
  if (!missing.length) return;
  markProviderSelectionEdited();
  for (const id of missing) providerSelection.delete(id);
  providerSelectionSaveError = "";
  renderProvidersPicker();
  toast.success(
    `Removed ${formatNumber(missing.length)} missing ${missing.length === 1 ? "subscription" : "subscriptions"}`
  );
});

providersDiscardBtn.addEventListener("click", discardProviderChanges);
providersReloadBtn.addEventListener("click", reloadProviderSelection);
providersSelectionSave.addEventListener("click", () => {
  void saveProviderSelection();
});

const saveDefaults = async () => {
  if (!defaultsLoaded) {
    queueDefaultsSave();
    return;
  }
  const token = getAdminToken();
  if (!token && !hasAdminCredential()) {
    setDefaultsBadge("bad", "Missing token");
    return;
  }

  if (defaultsSaving) {
    queueDefaultsSave();
    return;
  }
  const saveTarget = defaultsTarget();
  if (defaultsSaveQueued) {
    if (defaultsSaveQueuedTarget !== saveTarget) {
      clearDefaultsSaveQueue();
      return;
    }
    clearDefaultsSaveQueue();
  }
  defaultsSaving = true;
  const saveLoadId = defaultsLoadId;
  const saveRevision = defaultsEditRevision;
  const model = defaultsModelSelect.value;
  const reasoning = defaultsReasoningSelect.value;
  const limitValue = parseKernelLimitValue(defaultsKernelLimitInput.value, setDefaultsBadge);
  if (limitValue === null) {
    defaultsSaving = false;
    return;
  }
  const windowResult = parseKernelWindowValue(defaultsKernelWindowInput.value, setDefaultsBadge);
  if (!windowResult.ok || windowResult.value === null) {
    setDefaultsBadge("bad", "Window required");
    defaultsSaving = false;
    return;
  }
  setDefaultsBadge("unknown", "Saving...");

  try {
    const res = await fetch(saveTarget, {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        Authorization: `Bearer ${token}`,
      },
      body: JSON.stringify({
        model,
        reasoning_effort: reasoning,
        kernel_policy_limit_requests: limitValue,
        kernel_policy_window_ms: windowResult.value,
      }),
    });
    const data = await res.json().catch(() => null);
    if (saveTarget !== defaultsTarget()) {
      if (defaultsSaveQueuedTarget === saveTarget) clearDefaultsSaveQueue();
      return;
    }
    if (saveLoadId !== defaultsLoadId && !defaultsSaveQueued) return;
    if (!res.ok) {
      setDefaultsBadge("bad", data?.error?.message ?? "Error");
      return;
    }
    const saved = data?.defaults;
    const summary = saved?.model && saved?.reasoning_effort ? `${saved.model} · ${saved.reasoning_effort}` : "Saved";
    if (saveRevision === defaultsEditRevision) {
      if (typeof saved?.kernel_policy_limit_requests === "number") {
        defaultsKernelLimitInput.value = String(Math.trunc(saved.kernel_policy_limit_requests));
      }
      if (typeof saved?.kernel_policy_window_ms === "number") {
        defaultsKernelWindowInput.value = String(Math.trunc(saved.kernel_policy_window_ms));
      }
      defaultsTouched = false;
      setDefaultsBadge("ok", summary);
    } else {
      queueDefaultsSave();
      setDefaultsBadge("unknown", "Saving latest changes...");
    }
  } catch {
    setDefaultsBadge("bad", "Offline");
  } finally {
    defaultsSaving = false;
    if (defaultsSaveQueued) {
      if (defaultsSaveQueuedTarget !== defaultsTarget()) clearDefaultsSaveQueue();
      else scheduleDefaultsSave();
    }
  }
};

const cachedPayload = (snapshot) =>
  snapshot?.payload && typeof snapshot.payload === "object" ? snapshot.payload : null;

const cachedList = (snapshot, key = "data") => {
  const payload = cachedPayload(snapshot);
  return Array.isArray(payload?.[key]) ? payload[key] : null;
};

const cachedKernelResult = (snapshot, key) => {
  const records = cachedList(snapshot, key);
  return records
    ? { ok: true, message: "", records }
    : { ok: false, message: "Cached response unavailable", records: [] };
};

const hydrateAdminSnapshots = async () => {
  const scope = adminCacheScope;
  const epoch = adminCacheEpoch;
  if (!scope || !adminAccessState.isAdmin) return;

  const paths = [
    "/admin/api-keys?include_usage=1",
    "/admin/passkey-users",
    "/admin/kernel-policy-queue",
    "/admin/kernel-pubkeys",
    "/admin/kernel-usage?scope=org&list=1&inventory=1",
    "/admin/kernel-usage?scope=repo&list=1&inventory=1",
    "/admin/kernel-usage?scope=org&list=1",
    "/admin/kernel-usage?scope=repo&list=1",
    "/admin/codex/models",
    "/admin/defaults",
    "/admin/subscriptions",
    "/admin/providers",
    "/admin/providers/capacity",
    "/admin/errors?limit=1",
    "/admin/errors?limit=200",
  ];
  const snapshots = await Promise.all(paths.map((path) => readAdminSnapshot(path)));
  if (scope !== adminCacheScope || epoch !== adminCacheEpoch || !adminAccessState.isAdmin) return;

  const [
    keysSnapshot,
    usersSnapshot,
    queueSnapshot,
    pubkeysSnapshot,
    orgUsageSnapshot,
    repoUsageSnapshot,
    orgPolicySnapshot,
    repoPolicySnapshot,
    modelsSnapshot,
    defaultsSnapshot,
    upstreamSnapshot,
    providersSnapshot,
    capacitySnapshot,
    capacityErrorsSnapshot,
    errorsSnapshot,
  ] = snapshots;

  const keys = cachedList(keysSnapshot);
  if (keys && keysLoadedAt <= keysSnapshot.savedAt) {
    allKeys = keys;
    keysLoadedAt = keysSnapshot.savedAt;
    renderKeys(allKeys, currentKeyView);
    setKeysBadge("unknown", "Cached · refreshing");
  }

  const users = cachedList(usersSnapshot);
  if (adminAccessState.isAdmin && users && passkeyUsersLoadedAt <= usersSnapshot.savedAt) {
    passkeyUsers = users;
    passkeyUsersLoadedAt = usersSnapshot.savedAt;
    renderPasskeyUsers(passkeyUsers);
    setPasskeyUsersBadge("unknown", "Cached · refreshing");
  }

  const queue = cachedList(queueSnapshot);
  if (queue && kernelQueueLoadedAt <= queueSnapshot.savedAt) {
    kernelQueueItems = queue;
    kernelQueueLoadedAt = queueSnapshot.savedAt;
    renderKernelPolicyQueue(kernelQueueItems);
    setKernelQueueBadge("unknown", "Cached · refreshing");
  }

  const pubkeys = cachedList(pubkeysSnapshot);
  if (pubkeys && kernelPubKeysLoadedAt <= pubkeysSnapshot.savedAt) {
    kernelPubKeys = pubkeys;
    kernelPubKeysLoadedAt = pubkeysSnapshot.savedAt;
    renderKernelPubKeys(kernelPubKeys);
    setKernelPubKeysBadge("unknown", "Cached · refreshing");
  }

  const cachedKernelResults = [
    cachedKernelResult(orgUsageSnapshot, "usage"),
    cachedKernelResult(repoUsageSnapshot, "usage"),
    cachedKernelResult(orgPolicySnapshot, "limits"),
    cachedKernelResult(repoPolicySnapshot, "limits"),
  ];
  if (cachedKernelResults.every((result) => result.ok)) {
    const [orgUsageResult, repoUsageResult, orgPolicyResult, repoPolicyResult] = cachedKernelResults;
    const cachedAt = Math.min(
      orgUsageSnapshot.savedAt,
      repoUsageSnapshot.savedAt,
      orgPolicySnapshot.savedAt,
      repoPolicySnapshot.savedAt
    );
    if (kernelListLoadedAt <= cachedAt) {
      kernelPolicyState = buildKernelPolicyStateFromLists(orgPolicyResult, repoPolicyResult);
      kernelListRecords = {
        org: mergeKernelRecords(orgUsageResult.records, orgPolicyResult.records, "org"),
        repo: mergeKernelRecords(repoUsageResult.records, repoPolicyResult.records, "repo"),
      };
      const result = renderKernelList(kernelListRecords, kernelPolicyState);
      kernelListLoadedAt = cachedAt;
      setKernelListBadge("unknown", `Cached · ${formatKernelListBadge(result)}`);
    }
  }

  const modelsPayload = cachedPayload(modelsSnapshot);
  const defaultsPayload = cachedPayload(defaultsSnapshot);
  const models = Array.isArray(modelsPayload?.data?.models)
    ? modelsPayload.data.models.filter((model) => typeof model?.slug === "string")
    : [];
  if (
    models.length &&
    defaultsPayload &&
    defaultsLoadedAt <= Math.min(modelsSnapshot.savedAt, defaultsSnapshot.savedAt)
  ) {
    const serverDefaults = {
      model: typeof defaultsPayload?.defaults?.model === "string" ? defaultsPayload.defaults.model : "",
      reasoning_effort:
        typeof defaultsPayload?.defaults?.reasoning_effort === "string"
          ? defaultsPayload.defaults.reasoning_effort
          : "",
      kernel_policy_limit_requests:
        typeof defaultsPayload?.defaults?.kernel_policy_limit_requests === "number"
          ? Math.trunc(defaultsPayload.defaults.kernel_policy_limit_requests)
          : DEFAULT_KERNEL_POLICY_LIMIT,
      kernel_policy_window_ms:
        typeof defaultsPayload?.defaults?.kernel_policy_window_ms === "number"
          ? Math.trunc(defaultsPayload.defaults.kernel_policy_window_ms)
          : DEFAULT_KERNEL_POLICY_WINDOW_MS,
    };
    const result = applyDefaultsSnapshot({ models, meta: modelsPayload.data }, serverDefaults, {
      preserveInputs: defaultsTouched,
    });
    renderMeteredQuotaDiagnostics(defaultsPayload?.metered_quota);
    defaultsLoaded = true;
    defaultsLoadedAt = Math.min(modelsSnapshot.savedAt, defaultsSnapshot.savedAt);
    if (result && !defaultsTouched) setDefaultsBadge("unknown", "Cached · refreshing");
  }

  const subscriptionsPayload = cachedPayload(upstreamSnapshot);
  if (
    subscriptionsPayload &&
    typeof subscriptionsPayload.providers === "object" &&
    subscriptionsLoadedAt <= upstreamSnapshot.savedAt
  ) {
    latestSubscriptions = subscriptionsPayload;
    subscriptionsLoadedAt = upstreamSnapshot.savedAt;
    subscriptionsError = "";
    renderAccessSubscriptions();
    renderSubscriptionManagement();
  }

  const providersPayload = cachedPayload(providersSnapshot);
  if (providersPayload && providersLoadedAt <= providersSnapshot.savedAt) {
    latestProviderHealth = providersPayload;
    providersLoadedAt = providersSnapshot.savedAt;
  }

  const capacityPayload = cachedPayload(capacitySnapshot);
  const capacityErrorsPayload = cachedPayload(capacityErrorsSnapshot);
  if (capacityPayload && providerCapacityLoadedAt <= capacitySnapshot.savedAt) {
    renderProviderCapacity(
      capacityPayload,
      Array.isArray(capacityErrorsPayload?.five_xx_buckets) ? capacityErrorsPayload.five_xx_buckets : []
    );
    providerCapacityLoadedAt = capacitySnapshot.savedAt;
    providerCapacityUpdated.textContent = `Cached ${formatDate(capacitySnapshot.savedAt)} · refreshing`;
    setBadge(providerCapacityBadge, "unknown", "Cached · refreshing");
  } else if (latestProviderCapacityChartState?.sources) {
    renderProviderCapacityList(
      latestProviderCapacityChartState.sources,
      latestProviderCapacityChartState.claude,
      latestProviderCapacityChartState.claudeAccounts
    );
  }

  const errors = cachedList(errorsSnapshot);
  if (errors && errorsLoadedAt <= errorsSnapshot.savedAt) {
    renderAdminErrors(errors);
    errorsUpdated.textContent = `Cached ${formatDate(errorsSnapshot.savedAt)} · refreshing`;
    setBadge(errorsBadge, "unknown", "Cached · refreshing");
    errorsLoadedAt = errorsSnapshot.savedAt;
  }

  updateAccessApiKeysSummary();
  updateAccessGithubSummary();
  updateAccessPubkeysSummary();
};

const scheduleDefaultsSave = debounce(() => {
  void saveDefaults();
}, 500);
cancelDefaultsSaveSchedule = scheduleDefaultsSave.cancel;

restoreSettings();
syncCreateUsageLimitControls();
syncCreatePaidFallbackControls();
setAuthBadge("unknown", "Not checked");
setSignedInState(false);
setCreateBadge("unknown", "Idle");
setKeysBadge("unknown", "Not loaded");
setPasskeyUsersBadge("unknown", "Not loaded");
setBadge(errorsBadge, "unknown", "Not loaded");
setErrorsMessage("Sign in to load gateway errors.");
setDefaultsBadge("unknown", "Idle");
clearMeteredQuotaDiagnostics();
setMeteredQuotaBadge("unknown", "Idle");
setKernelListBadge("unknown", "Not loaded");
setKernelNewBadge("unknown", "Idle");
setKernelQueueBadge("unknown", "Not loaded");
setKernelPubKeysBadge("unknown", "Not loaded");
setKernelPubKeyCreateBadge("unknown", "Idle");
setKeyListMessage("Sign in with Passport to load API keys.");
setPasskeyUsersMessage("Sign in with Passport to manage passkey users.");
setKernelListMessage(getKernelListMissingTokenMessage());
setKernelQueueMessage(getKernelQueueMissingTokenMessage());
setKernelPubKeysMessage("Sign in with Passport to load kernel attestation keys.");
renderAccessSubscriptions();
renderSubscriptionManagement();
kernelFilterInput.value = "";
kernelShowSelect.value = "all";
switchKeysView("active");
setKernelNewPanelOpen(false);
resetKernelPubKeyForm();
const initialHashView = getHashView();
if (initialHashView === "session") setAuthWidgetOpen(true);
resetAdminPrefetchState("Checking admin session...");
setAdminView(ADMIN_VIEW_DEFAULT, { allowInaccessible: true });
if (initialHashView && initialHashView !== "session") setAdminView(initialHashView, { focusAuth: false });
setAuthBadge("unknown", "Checking...");
setAdminAccessState({ checked: false, isAdmin: false, isSuperAdmin: false });
scheduleTokenCheck();

const refreshAnalyticsView = () => {
  // Every loader returns early while its own request is in flight, so the
  // visible poll and a resume refresh can never stack duplicate requests.
  void loadProviders();
  void loadProviderCapacity();
  void loadGeminiQuota();
};

bindForegroundRefresh(() => {
  if (!getAdminToken()) void testAdminToken();
  if (!adminAccessState.isAdmin || !hasAdminCredential()) return;
  if (currentAdminView === "analytics") {
    // Resume refreshes the quota panels immediately instead of waiting for
    // the next visible poll tick or a full reload.
    refreshAnalyticsView();
  } else if (currentAdminView === "defaults") {
    void loadDefaults({ preserveInputs: true });
  }
});

authWidgetToggle.addEventListener("click", () => {
  setAuthWidgetOpen(authWidgetPanel.hidden, { focus: authWidgetPanel.hidden });
});

authWidgetClose.addEventListener("click", () => {
  setAuthWidgetOpen(false);
  authWidgetToggle.focus();
});

showTokenInput.addEventListener("change", () => {
  tokenInput.type = showTokenInput.checked ? "text" : "password";
});

tokenInput.addEventListener("input", () => {
  clearAdminSnapshotScope();
  if (localDevelopmentAutoAuth && tokenInput.value.trim() !== LOCAL_DEVELOPMENT_ADMIN_TOKEN) {
    localDevelopmentAutoAuth = false;
  }
  persistTokenIfEnabled();
  invalidateAdminErrors("Sign in to load gateway errors.");
  invalidateAdminModels("Sign in to load the model catalog.");
  invalidateProviderSelection("Sign in to load the provider roster.");
  keysLoadedAt = 0;
  passkeyUsersLoadedAt = 0;
  defaultsLoaded = false;
  defaultsLoadedAt = 0;
  kernelListLoadedAt = 0;
  kernelQueueLoadedAt = 0;
  kernelPubKeysLoadedAt = 0;
  subscriptionsLoadedAt = 0;
  providersLoadId += 1;
  providersLoading = false;
  providersLoadedAt = 0;
  providerCapacityLoadedForOpen = false;
  providerCapacityLoadedAt = 0;
  latestProviderCapacityChartState = null;
  latestProviderHealth = null;
  providerCapacityChart.replaceChildren();
  renderPromptCacheWarnings();
  providerCapacityLedger.textContent = "";
  delete providerCapacityLedger.dataset.tone;
  clearApiKeyRequestLogCaches();
  if (!hasAdminCredential()) {
    setAuthBadge("bad", "Missing token");
    setAdminAccessState({ checked: true, isAdmin: false, isSuperAdmin: false });
    setSignedInState(false);
    setKeysBadge("unknown", "Not loaded");
    setKeyListMessage("Sign in with Passport to load API keys.");
    setPasskeyUsersBadge("unknown", "Not loaded");
    setPasskeyUsersMessage("Sign in with Passport to manage passkey users.");
    setKernelListBadge("unknown", "Not loaded");
    setKernelListMessage(getKernelListMissingTokenMessage());
    setKernelQueueBadge("unknown", "Not loaded");
    setKernelQueueMessage(getKernelQueueMissingTokenMessage());
    setKernelPubKeysBadge("unknown", "Not loaded");
    setKernelPubKeysMessage("Sign in with Passport to load kernel attestation keys.");
    allKeys = [];
    scheduleKeyExpiryRefresh();
    passkeyUsers = [];
    kernelQueueItems = [];
    kernelPubKeys = [];
    kernelPubKeysLoadedAt = 0;
    keysLoadedAt = 0;
    resetAdminPrefetchState("Sign in to prepare the admin views.");
  } else {
    setAuthBadge("unknown", "Checking...");
    setAdminAccessState({ checked: false, isAdmin: false, isSuperAdmin: false });
    resetAdminPrefetchState("Checking admin session...");
  }
  scheduleTokenCheck();
  if (currentAdminView === "keys") {
    void ensureKeysLoaded();
  }
  if (currentAdminView === "users") {
    void ensurePasskeyUsersLoaded();
  }
  if (currentAdminView === "defaults") {
    void loadDefaults();
  }
  if (currentAdminView === "kernel") {
    void loadKernelList();
    void ensureKernelPolicyQueueLoaded();
    void refreshAccessOverview();
  }
  if (currentAdminView === "pubkeys") {
    void ensureKernelPubKeysLoaded();
  }
});

rememberTokenInput.addEventListener("change", () => {
  if (rememberTokenInput.checked) {
    storage.set(STORAGE_KEYS.rememberToken, "1");
    persistTokenIfEnabled();
    return;
  }
  storage.remove(STORAGE_KEYS.rememberToken);
  storage.remove(STORAGE_KEYS.token);
  setSignedInState(hasAdminCredential());
});

passkeyHandleInput.addEventListener("input", () => {
  schedulePasskeyHandlePersist();
});

const openPassportLogin = () => {
  globalThis.location.assign(buildBackendUrl("/auth/login?return_to=%2Fadmin", resolveBaseUrl()));
};
passportLoginBtn.addEventListener("click", openPassportLogin);
passportWidgetLoginBtn.addEventListener("click", openPassportLogin);

passkeyLoginBtn.addEventListener("click", () => {
  void runPasskeyLogin();
});

passkeyRegisterBtn.addEventListener("click", async () => {
  const passkeyBaseUrl = getPasskeyBaseUrl();
  setPasskeyStatus("unknown", "Registering...");
  passkeyLoginBtn.disabled = true;
  passkeyRegisterBtn.disabled = true;
  try {
    const registrationToken = await getRegistrationAdminToken();
    const result = await registerPasskey({
      handle: passkeyHandleInput.value,
      token: registrationToken,
      baseUrl: passkeyBaseUrl,
    });
    if (result.handle) setPasskeyHandleValue(result.handle);
    if (isRemoteRelayOrigin() && relaySessionActive) {
      setSignedInState(true, { canRegisterPasskey: true, deviceRegistered: true });
    } else {
      applySignedInToken(result.token, { deviceRegistered: true });
    }
    setPasskeyStatus("ok", "Passkey registered");
    postAuthRelayResult(result);
  } catch (error) {
    setPasskeyStatus("bad", error?.message ?? "Passkey registration failed");
  } finally {
    passkeyLoginBtn.disabled = false;
    passkeyRegisterBtn.disabled = false;
  }
});

signOutBtn.addEventListener("click", async () => {
  const token = getAdminToken();
  signOutBtn.disabled = true;
  try {
    await signOut({
      token: isRemoteRelayOrigin() && relaySessionActive ? "" : token,
      baseUrl: resolveBaseUrl(),
      corsOrigin: isRemoteRelayOrigin() ? globalThis.location.origin : "",
      passportSession: passportSessionActive,
    });
    passportSessionActive = false;
    relaySessionActive = false;
    tokenInput.value = "";
    rememberTokenInput.checked = false;
    setAuthBadge("bad", "Missing token");
    setSignedInState(false);
    tokenInput.dispatchEvent(new Event("input", { bubbles: true }));
  } catch (error) {
    setAuthBadge("bad", error?.message ?? "Sign-out is unavailable. Try again.");
  } finally {
    signOutBtn.disabled = false;
  }
});

globalThis.addEventListener("storage", (event) => {
  if (event.key === STORAGE_KEYS.rememberToken) {
    rememberTokenInput.checked = event.newValue === "1";
    return;
  }
  if (event.key === STORAGE_KEYS.passkeyHandle) {
    passkeyHandleInput.value = event.newValue ?? "";
    return;
  }
  if (event.key === STORAGE_KEYS.passkeyCredentialIds) {
    setSignedInState(hasAdminCredential());
    return;
  }
  if (event.key !== STORAGE_KEYS.token) return;
  if (event.newValue === null) {
    tokenInput.value = "";
    setAuthBadge("bad", "Missing token");
    setAdminAccessState({ checked: true, isAdmin: false, isSuperAdmin: false });
    setSignedInState(false);
    tokenInput.dispatchEvent(new Event("input", { bubbles: true }));
    return;
  }
  if (!rememberTokenInput.checked) return;
  tokenInput.value = event.newValue ?? "";
  setAdminAccessState({ checked: false, isAdmin: false, isSuperAdmin: false });
  tokenInput.dispatchEvent(new Event("input", { bubbles: true }));
});

globalThis.addEventListener("hashchange", () => {
  const hashView = getHashView();
  if (!hashView) return;
  if (hashView === "session") {
    setAuthWidgetOpen(true, { focus: true });
    return;
  }
  setAdminView(hashView, { focusAuth: true });
});

baseSelect.addEventListener("change", () => {
  clearAdminSnapshotScope();
  storage.set(STORAGE_KEYS.base, getBaseChoice());
  if (canUseLocalDevelopmentAuth()) applyLocalDevelopmentAuth();
  else clearLocalDevelopmentAuth();
  updateBasePreview();
  setAuthBadge("unknown", "Not checked");
  setAdminAccessState({ checked: false, isAdmin: false, isSuperAdmin: false });
  setSignedInState(false);
  setCreateBadge("unknown", "Idle");
  setKeysBadge("unknown", "Not loaded");
  setPasskeyUsersBadge("unknown", "Not loaded");
  invalidateAdminErrors("Target changed. Sign in to load gateway errors.");
  invalidateAdminModels("Target changed. Loading the model catalog...");
  invalidateProviderSelection("Target changed. Loading the provider roster...");
  setDefaultsBadge("unknown", "Idle");
  setKernelListBadge("unknown", "Not loaded");
  setKernelNewBadge("unknown", "Idle");
  setKernelQueueBadge("unknown", "Not loaded");
  setKernelPubKeysBadge("unknown", "Not loaded");
  setKernelPubKeyCreateBadge("unknown", "Idle");
  setKeyListMessage("Target changed. Loading API keys...");
  setPasskeyUsersMessage("Target changed. Loading passkey users...");
  setKernelListMessage(getKernelListTargetChangedMessage());
  setKernelQueueMessage(getKernelQueueTargetChangedMessage());
  setKernelPubKeysMessage("Target changed. Loading kernel attestation keys...");
  clearCreateResult();
  setKernelNewPanelOpen(false);
  resetKernelPubKeyForm();
  allKeys = [];
  scheduleKeyExpiryRefresh();
  keysLoadedAt = 0;
  passkeyUsers = [];
  passkeyUsersLoadedAt = 0;
  defaultsLoaded = false;
  defaultsLoadedAt = 0;
  defaultsLoadId += 1;
  defaultsEditRevision += 1;
  clearDefaultsSaveQueue();
  kernelListLoadedAt = 0;
  kernelListLoadId += 1;
  kernelQueueItems = [];
  kernelQueueLoadedAt = 0;
  kernelPubKeys = [];
  kernelPubKeysLoadedAt = 0;
  subscriptionsLoadedAt = 0;
  providersLoadId += 1;
  providersLoading = false;
  providersLoadedAt = 0;
  providerCapacityLoadedForOpen = false;
  providerCapacityLoadedAt = 0;
  latestProviderCapacityChartState = null;
  latestProviderHealth = null;
  providerCapacityChart.replaceChildren();
  renderPromptCacheWarnings();
  providerCapacityLedger.textContent = "";
  delete providerCapacityLedger.dataset.tone;
  resetAdminPrefetchState(hasAdminCredential() ? "Checking admin session..." : "Sign in to prepare the admin views.");
  scheduleTokenCheck();
  if (currentAdminView === "keys") {
    void ensureKeysLoaded();
  }
  if (currentAdminView === "users") {
    void ensurePasskeyUsersLoaded();
  }
  if (currentAdminView === "defaults") {
    void loadDefaults();
  }
  if (currentAdminView === "kernel") {
    void loadKernelList();
    void ensureKernelPolicyQueueLoaded();
    void refreshAccessOverview();
  }
  if (currentAdminView === "pubkeys") {
    void ensureKernelPubKeysLoaded();
  }
});

keyExpiresSelect.addEventListener("change", () => {
  storage.set(STORAGE_KEYS.expiresPreset, keyExpiresSelect.value);
});
keyWindowPreset1m.addEventListener("click", () => {
  keyUsageWindowInput.value = "60000";
});
keyWindowPreset1h.addEventListener("click", () => {
  keyUsageWindowInput.value = "3600000";
});
keyWindowPreset1d.addEventListener("click", () => {
  keyUsageWindowInput.value = "86400000";
});
keyWindowPreset1w.addEventListener("click", () => {
  keyUsageWindowInput.value = "604800000";
});
keyPaidFallbackEnabledInput.addEventListener("change", () => {
  syncCreatePaidFallbackControls();
  setCreateBadge("unknown", "Editing...");
  if (keyPaidFallbackEnabledInput.checked && !keyPaidFallbackLimitUnlimitedInput.checked) {
    keyPaidFallbackLimitInput.focus();
  }
});

keyUsageLimitInput.addEventListener("input", () => {
  if (!keyUsageLimitUnlimitedInput.checked) {
    lastFiniteUsageLimitValue = finiteValueOrFallback(keyUsageLimitInput.value, DEFAULT_FINITE_USAGE_LIMIT);
  }
});

keyUsageLimitUnlimitedInput.addEventListener("change", () => {
  if (keyUsageLimitUnlimitedInput.checked) {
    lastFiniteUsageLimitValue = finiteValueOrFallback(keyUsageLimitInput.value, DEFAULT_FINITE_USAGE_LIMIT);
  }
  keyUsageLimitInput.value = lastFiniteUsageLimitValue;
  syncCreateUsageLimitControls();
  setCreateBadge("unknown", "Editing...");
});

keyPaidFallbackLimitInput.addEventListener("input", () => {
  if (!keyPaidFallbackLimitUnlimitedInput.checked) {
    lastFinitePaidFallbackLimitValue = finiteValueOrFallback(
      keyPaidFallbackLimitInput.value,
      DEFAULT_FINITE_PAID_FALLBACK_LIMIT,
      {
        positive: true,
      }
    );
  }
});

keyPaidFallbackLimitUnlimitedInput.addEventListener("change", () => {
  if (keyPaidFallbackLimitUnlimitedInput.checked) {
    lastFinitePaidFallbackLimitValue = finiteValueOrFallback(
      keyPaidFallbackLimitInput.value,
      DEFAULT_FINITE_PAID_FALLBACK_LIMIT,
      {
        positive: true,
      }
    );
  }
  keyPaidFallbackLimitInput.value = lastFinitePaidFallbackLimitValue;
  syncCreatePaidFallbackControls();
  setCreateBadge("unknown", "Editing...");
});

viewTabKeys.addEventListener("click", () => setAdminView("keys", { hashMode: "push", focusAuth: true }));
viewTabUsers.addEventListener("click", () => setAdminView("users", { hashMode: "push", focusAuth: true }));
viewTabKernel.addEventListener("click", () => setAdminView("kernel", { hashMode: "push", focusAuth: true }));
viewTabPubkeys.addEventListener("click", () => setAdminView("pubkeys", { hashMode: "push", focusAuth: true }));
viewTabDefaults.addEventListener("click", () => setAdminView("defaults", { hashMode: "push", focusAuth: true }));
viewTabModels.addEventListener("click", () => setAdminView("models", { hashMode: "push", focusAuth: true }));
viewTabAnalytics.addEventListener("click", () => setAdminView("analytics", { hashMode: "push", focusAuth: true }));
viewTabProviders.addEventListener("click", () => setAdminView("providers", { hashMode: "push", focusAuth: true }));
viewTabErrors.addEventListener("click", () => setAdminView("errors", { hashMode: "push", focusAuth: true }));
viewTabSupervisor.addEventListener("click", () => setAdminView("supervisor", { hashMode: "push", focusAuth: true }));
bindTablistKeyboard(viewTabKeys.closest('[role="tablist"]'));
bindTablistKeyboard(keysTabActive.closest('[role="tablist"]'));

globalThis.setInterval(() => {
  if (currentAdminView !== "analytics" || document.visibilityState !== "visible") return;
  refreshAnalyticsView();
}, 30_000);

createKeyBtn.addEventListener("click", () => {
  void createKey();
});

keyChangesLoadMoreBtn.addEventListener("click", () => {
  void loadKeyChanges({ append: true });
});

kernelNewToggle.addEventListener("click", () => {
  const nextOpen = kernelNewPanel.hidden;
  setKernelNewPanelOpen(nextOpen);
  if (nextOpen) kernelNewOwnerInput.focus();
});

kernelNewPreset1m.addEventListener("click", () => {
  setKernelNewWindowPreset(60000);
  setKernelNewBadge("unknown", "Editing...");
});
kernelNewPreset1h.addEventListener("click", () => {
  setKernelNewWindowPreset(3600000);
  setKernelNewBadge("unknown", "Editing...");
});
kernelNewPreset1d.addEventListener("click", () => {
  setKernelNewWindowPreset(86400000);
  setKernelNewBadge("unknown", "Editing...");
});
kernelNewPreset1w.addEventListener("click", () => {
  setKernelNewWindowPreset(604800000);
  setKernelNewBadge("unknown", "Editing...");
});

kernelNewSaveBtn.addEventListener("click", () => {
  void saveNewKernelLimit();
});

kernelNewOwnerInput.addEventListener("input", () => setKernelNewBadge("unknown", "Editing..."));
kernelNewRepoInput.addEventListener("input", () => setKernelNewBadge("unknown", "Editing..."));
kernelNewLimitInput.addEventListener("input", () => setKernelNewBadge("unknown", "Editing..."));
kernelNewWindowInput.addEventListener("input", () => setKernelNewBadge("unknown", "Editing..."));
kernelNewExpiresInput.addEventListener("input", () => setKernelNewBadge("unknown", "Editing..."));
kernelNewNeverInput.addEventListener("change", () => {
  kernelNewExpiresInput.disabled = kernelNewNeverInput.checked;
  if (kernelNewNeverInput.checked) kernelNewExpiresInput.value = "";
  setKernelNewBadge("unknown", "Editing...");
});

kernelFilterInput.addEventListener("input", () => {
  refreshKernelListDebounced();
});
kernelShowSelect.addEventListener("change", () => {
  refreshKernelList();
});
kernelSortSelect.addEventListener("change", () => {
  refreshKernelList();
});

kernelPubKeyCreateBtn.addEventListener("click", () => {
  void createKernelPubKey();
});
kernelPubKeyAppIdInput.addEventListener("input", () => setKernelPubKeyCreateBadge("unknown", "Editing..."));
kernelPubKeyOwnerInput.addEventListener("input", () => setKernelPubKeyCreateBadge("unknown", "Editing..."));
kernelPubKeyPemInput.addEventListener("input", () => setKernelPubKeyCreateBadge("unknown", "Editing..."));

keysTabAll.addEventListener("click", () => switchKeysView("all"));
keysTabActive.addEventListener("click", () => switchKeysView("active"));
keysTabExpired.addEventListener("click", () => switchKeysView("expired"));
keysTabRevoked.addEventListener("click", () => switchKeysView("revoked"));

defaultsModelSelect.addEventListener("change", () => {
  if (!defaultsLoaded) return;
  const model = defaultsModelSelect.value;
  updateReasoningOptions(model, defaultsReasoningSelect.value);
  markDefaultsEditing();
});

defaultsReasoningSelect.addEventListener("change", () => {
  if (!defaultsLoaded) return;
  markDefaultsEditing();
});

const markDefaultsEditing = () => {
  if (!defaultsLoaded) return;
  defaultsTouched = true;
  defaultsEditRevision += 1;
  setDefaultsBadge("unknown", "Editing...");
  if (defaultsSaving) {
    queueDefaultsSave();
    return;
  }
  scheduleDefaultsSave();
};

defaultsKernelLimitInput.addEventListener("input", () => {
  markDefaultsEditing();
});

defaultsKernelWindowInput.addEventListener("input", () => {
  markDefaultsEditing();
});

defaultsKernelWindowPreset1m.addEventListener("click", () => {
  if (!defaultsLoaded) return;
  defaultsKernelWindowInput.value = "60000";
  markDefaultsEditing();
});
defaultsKernelWindowPreset1h.addEventListener("click", () => {
  if (!defaultsLoaded) return;
  defaultsKernelWindowInput.value = "3600000";
  markDefaultsEditing();
});
defaultsKernelWindowPreset1d.addEventListener("click", () => {
  if (!defaultsLoaded) return;
  defaultsKernelWindowInput.value = "86400000";
  markDefaultsEditing();
});
defaultsKernelWindowPreset1w.addEventListener("click", () => {
  if (!defaultsLoaded) return;
  defaultsKernelWindowInput.value = "604800000";
  markDefaultsEditing();
});

const startAuthRelayIfRequested = async () => {
  if (!isAuthRelayMode) return;
  setAuthWidgetOpen(true);
  passkeyRegisterBtn.hidden = true;
  setAuthBadge("unknown", "Relay sign-in");
  setPasskeyStatus("unknown", "Starting passkey sign-in...");
  passkeyLoginBtn.disabled = true;
  try {
    await runPasskeyLogin({ automatic: true });
  } catch (error) {
    setPasskeyStatus("bad", `${formatPasskeyLoginError(error)} Click the sign-in button to continue.`);
  } finally {
    passkeyLoginBtn.disabled = false;
  }
};

void startAuthRelayIfRequested();
