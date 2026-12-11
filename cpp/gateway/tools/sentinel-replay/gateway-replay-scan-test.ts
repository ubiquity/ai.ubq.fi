/** Opt-in integration with an unchanged, explicitly pinned public Sentinel checkout. */
type ObjectValue = Record<string, unknown>;
const encoder = new TextEncoder();
const decoder = new TextDecoder();
const publicRepository = "https://github.com/ubiquity-sentinel/sentinel";

function require(condition: unknown, message: string): asserts condition {
  if (!condition) throw new Error(message);
}

function object(value: unknown): ObjectValue {
  require(
    value !== null && typeof value === "object" && !Array.isArray(value),
    "Expected an object",
  );
  return value as ObjectValue;
}

async function readJson(path: string | URL): Promise<ObjectValue> {
  return object(JSON.parse(await Deno.readTextFile(path)));
}

function base64url(bytes: Uint8Array): string {
  return btoa(String.fromCharCode(...bytes)).replace(/\+/g, "-").replace(
    /\//g,
    "_",
  ).replace(/=+$/, "");
}

function hex(bytes: Uint8Array): string {
  return Array.from(bytes, (byte) => byte.toString(16).padStart(2, "0")).join(
    "",
  );
}

async function digest(bytes: Uint8Array<ArrayBuffer>): Promise<string> {
  const hash = new Uint8Array(await crypto.subtle.digest("SHA-256", bytes));
  return hex(hash);
}

async function replayKey(
  bytes: Uint8Array<ArrayBuffer>,
  purpose: "encryption" | "fingerprint" | "case-group",
): Promise<CryptoKey> {
  const material = await crypto.subtle.importKey("raw", bytes, "HKDF", false, [
    "deriveKey",
  ]);
  return await crypto.subtle.deriveKey(
    {
      name: "HKDF",
      hash: "SHA-256",
      salt: encoder.encode("uos-sentinel-replay-v1"),
      info: encoder.encode(purpose),
    },
    material,
    purpose === "encryption"
      ? { name: "AES-GCM", length: 256 }
      : { name: "HMAC", hash: "SHA-256", length: 256 },
    false,
    purpose === "encryption" ? ["encrypt", "decrypt"] : ["sign"],
  );
}

// Match replay_observation::sentinelFailureSignature, including field order.
function failureSignature(observation: ObjectValue): string {
  return JSON.stringify({
    status: observation.status,
    stream: observation.stream,
    completed: observation.completed,
    terminal_type: observation.terminal_type,
    failure_kind: observation.failure_kind,
    framing_valid: observation.framing_valid,
    provider_route: observation.provider_route,
  });
}

// Match upstream_capture::canonicalSentinelUpstreamJson's UTF-16 key ordering.
function canonicalJson(value: unknown): string {
  if (Array.isArray(value)) return `[${value.map(canonicalJson).join(",")}]`;
  if (value !== null && typeof value === "object") {
    const entry = object(value);
    return `{${
      Object.keys(entry).sort().map((key) =>
        `${JSON.stringify(key)}:${canonicalJson(entry[key])}`
      ).join(",")
    }}`;
  }
  const encoded = JSON.stringify(value);
  require(encoded !== undefined, "Unsupported canonical JSON value");
  return encoded;
}

async function captureDigest(
  keyBytes: Uint8Array<ArrayBuffer>,
  purpose: "fingerprint" | "case-group",
  metadata: ObjectValue,
  body: Uint8Array<ArrayBuffer>,
): Promise<string> {
  const headers = object(metadata.compatibility_headers);
  const fields = [
    purpose === "fingerprint"
      ? "uos-sentinel-replay-v2:fingerprint"
      : "uos-sentinel-replay-v1:case-group",
    String(metadata.method),
    String(metadata.endpoint),
    Object.keys(headers).sort((a, b) => a.localeCompare(b)).map((name) =>
      `${name}:${headers[name]}`
    ).join("\n"),
  ].map((value) => encoder.encode(value));
  fields.push(body);
  if (purpose === "fingerprint") {
    fields.push(encoder.encode(String(metadata.failure_signature)));
    fields.push(encoder.encode(canonicalJson(metadata.upstream)));
  }
  // replay_envelope::frame prefixes every field with its uint64 BE byte length.
  const framed = new Uint8Array(
    fields.reduce((length, field) => length + 8 + field.length, 0),
  );
  const view = new DataView(framed.buffer);
  let offset = 0;
  for (const field of fields) {
    view.setBigUint64(offset, BigInt(field.length), false);
    framed.set(field, offset + 8);
    offset += 8 + field.length;
  }
  return hex(
    new Uint8Array(
      await crypto.subtle.sign(
        "HMAC",
        await replayKey(keyBytes, purpose),
        framed,
      ),
    ),
  );
}

async function makeCapture(fixture: ObjectValue, gitSha: string, now: number) {
  const request = object(fixture.request);
  const expected = object(fixture.expected);
  const body = encoder.encode(String(request.body));
  const bodyDigest = await digest(body);
  const clientObservation = {
    status: expected.status,
    stream: true,
    completed: false,
    terminal_type: "error",
    failure_kind: "read_error",
    framing_valid: true,
    provider_route: "chatgpt_codex",
    error_code: null,
    error_param: null,
    terminal_body_base64: null,
    terminal_body_truncated: false,
  };
  const metadata = {
    version: 3,
    captured_at_ms: now,
    endpoint: request.endpoint,
    method: request.method,
    content_type: request.contentType,
    compatibility_headers: {},
    failure_signature: failureSignature(clientObservation),
    observation: {
      status: expected.status,
      stream: true,
      completed: false,
      terminal_type: "error",
      failure_kind: "read_error",
      synthetic_terminal_type: null,
      provider_route: "chatgpt_codex",
    },
    client_observation: clientObservation,
    request_id: "synthetic-other-mime-read-error",
    git_sha: gitSha,
    deno_revision: "synthetic",
    upstream: fixture.upstream,
    settings: {
      source: "recorded_request_body",
      provider_route: "chatgpt_codex",
      model_requested: "synthetic",
      reasoning_requested: null,
      stream_requested: true,
      stream_observed: true,
    },
    capture_status: "ready",
    replay_coverage: "full",
    unavailable: [],
    body_sha256: bodyDigest,
    body_bytes: body.length,
    downstream: {
      terminal_type: "error",
      failure_kind: "read_error",
      error_code: null,
      error_param: null,
      body_base64: null,
      body_truncated: false,
    },
  };
  const metadataBytes = encoder.encode(JSON.stringify(metadata));
  const plaintext = new Uint8Array(4 + metadataBytes.length + body.length);
  new DataView(plaintext.buffer).setUint32(0, metadataBytes.length, false);
  plaintext.set(metadataBytes, 4);
  plaintext.set(body, 4 + metadataBytes.length);
  const compressed = await new Response(
    new Blob([plaintext]).stream().pipeThrough(new CompressionStream("gzip")),
  ).arrayBuffer();
  // All authentication material is generated in memory for this loopback fixture.
  const keyBytes = crypto.getRandomValues(new Uint8Array(32));
  const iv = crypto.getRandomValues(new Uint8Array(12));
  const fingerprint = await captureDigest(
    keyBytes,
    "fingerprint",
    metadata,
    body,
  );
  const caseGroupDigest = await captureDigest(
    keyBytes,
    "case-group",
    metadata,
    body,
  );
  const additionalData = encoder.encode(
    `uos-sentinel-replay-v1\0${fingerprint}`,
  );
  const ciphertext = new Uint8Array(
    await crypto.subtle.encrypt(
      { name: "AES-GCM", iv, additionalData },
      await replayKey(keyBytes, "encryption"),
      compressed,
    ),
  );
  return {
    keyBytes,
    metadata,
    capture: {
      manifest: {
        version: 1,
        capture_id: "synthetic-other-mime-read-error",
        fingerprint,
        case_group_digest: caseGroupDigest,
        captured_at_ms: now,
        expires_at_ms: now + 48 * 60 * 60 * 1000,
        algorithm: "AES-256-GCM",
        compression: "gzip",
        iv: base64url(iv),
        chunk_count: 1,
        ciphertext_bytes: ciphertext.length,
        request_id: metadata.request_id,
      },
      chunks: [base64url(ciphertext)],
    },
  };
}

function assertScanReport(report: ObjectValue) {
  const summary = report.summary === undefined
    ? report
    : object(report.summary);
  for (const field of ["scanned", "replayable", "replayed"]) {
    require(summary[field] === 1, `Expected ${field}=1`);
  }
  require(
    object(summary.counts).reproduced === 1,
    "Expected counts.reproduced=1",
  );
  const objects = (value: unknown): ObjectValue[] => {
    if (Array.isArray(value)) return value.flatMap(objects);
    if (value === null || typeof value !== "object") return [];
    const entry = object(value);
    return [entry, ...Object.values(entry).flatMap(objects)];
  };
  const reproduced = objects(report).find((entry) =>
    entry.verdict === "reproduced" && entry.class === "read_error"
  );
  require(reproduced, "Scanner did not report reproduced/read_error");
  return { summary, reproduced };
}

async function command(
  executable: string,
  args: string[],
  cwd: string,
  env: Record<string, string>,
) {
  const result = await new Deno.Command(executable, {
    args,
    cwd,
    env,
    clearEnv: true,
    stdin: "null",
    stdout: "piped",
    stderr: "piped",
    signal: AbortSignal.timeout(120_000),
  }).output();
  require(
    result.success,
    `Integration subprocess failed (exit ${result.code})`,
  );
  return decoder.decode(result.stdout).trim();
}

async function run(config: ObjectValue) {
  require(
    Deno.build.os === "linux",
    "A qualified Linux fixture namespace is required",
  );
  const interfaces = new Set(Deno.networkInterfaces().map(({ name }) => name));
  require(
    interfaces.size === 1 && interfaces.has("lo"),
    "Refusing a non-loopback OS network namespace",
  );
  require(
    typeof config.sentinel_checkout === "string",
    "sentinel_checkout is required",
  );
  require(
    typeof config.sentinel_revision === "string" &&
      /^[0-9a-f]{40}$/.test(config.sentinel_revision),
    "A full Sentinel revision is required",
  );
  require(typeof config.consumer === "string", "consumer is required");
  const checkout = await Deno.realPath(config.sentinel_checkout);
  const consumer = await Deno.realPath(config.consumer);
  const gatewayCheckout = await Deno.realPath(
    new URL("../../../../", import.meta.url),
  );
  const work = await Deno.makeTempDir({ prefix: "sentinel-other-mime-" });
  const env: Record<string, string> = {
    PATH: "/usr/bin:/bin",
    HOME: `${work}/home`,
    TMPDIR: `${work}/tmp`,
    GIT_CONFIG_NOSYSTEM: "1",
  };
  await Deno.mkdir(env.HOME);
  await Deno.mkdir(env.TMPDIR);
  try {
    const git = (args: string[], cwd = checkout) =>
      command("/usr/bin/git", ["--no-optional-locks", ...args], cwd, env);
    const revision = await git(["rev-parse", "HEAD"]);
    require(
      revision === config.sentinel_revision,
      "Sentinel checkout does not match its pin",
    );
    const origin = (await git(["remote", "get-url", "origin"])).replace(
      /\.git$/,
      "",
    );
    require(origin === publicRepository, "Expected the public Sentinel origin");
    require(
      await git(["status", "--porcelain"]) === "",
      "Sentinel checkout must be unchanged",
    );
    const scanner = `${checkout}/ops/gateway-replay-scan.ts`;
    const scannerDigest = await digest(await Deno.readFile(scanner));
    const gatewayRevision = await git(["rev-parse", "HEAD"], gatewayCheckout);
    await command(consumer, ["--selftest"], work, env);
    const nativeResults: Record<string, ObjectValue> = {};
    for (const name of ["stream", "non-stream"]) {
      const fixture = await readJson(
        new URL(
          `../../tests/fixtures/sentinel-other-mime-${name}.json`,
          import.meta.url,
        ),
      );
      for (const field of ["request", "upstream", "expected"]) {
        await Deno.writeTextFile(
          `${work}/${field}.json`,
          JSON.stringify(fixture[field]),
        );
      }
      const actual = object(JSON.parse(
        await command(
          consumer,
          [
            "--request",
            `${work}/request.json`,
            "--upstream",
            `${work}/upstream.json`,
            "--expected",
            `${work}/expected.json`,
          ],
          work,
          env,
        ),
      ));
      for (const [key, value] of Object.entries(object(fixture.result))) {
        require(
          actual[key] === value,
          `Native ${name} result mismatch: ${key}`,
        );
      }
      nativeResults[name] = actual;
    }
    const fixture = await readJson(
      new URL(
        "../../tests/fixtures/sentinel-other-mime-stream.json",
        import.meta.url,
      ),
    );
    const now = Date.now();
    const { keyBytes, capture } = await makeCapture(
      fixture,
      gatewayRevision,
      now,
    );
    const adminKey = crypto.randomUUID();
    let exports = 0;
    let unexpectedRequests = 0;
    const server = Deno.serve(
      { hostname: "127.0.0.1", port: 0, onListen() {} },
      (request) => {
        const url = new URL(request.url);
        if (
          request.method !== "GET" ||
          url.pathname !== "/admin/sentinel/replay-captures" ||
          request.headers.get("authorization") !== `Bearer ${adminKey}`
        ) {
          unexpectedRequests++;
          return new Response(null, { status: 403 });
        }
        exports++;
        return Response.json({ data: [capture], cursor: null });
      },
    );
    try {
      const placeholders: Record<string, string> = {
        base_url: `http://127.0.0.1:${server.addr.port}`,
        admin_key: adminKey,
        replay_key: base64url(keyBytes),
        consumer,
        gateway_checkout: gatewayCheckout,
        report: `${work}/scan-report.json`,
        since: new Date(now - 60_000).toISOString(),
        until: new Date(now + 60_000).toISOString(),
      };
      const expand = (value: unknown) => {
        require(
          typeof value === "string",
          "Scanner arguments and environment must be strings",
        );
        return value.replace(/\{([a-z_]+)\}/g, (_, key: string) => {
          require(key in placeholders, "Unknown scanner placeholder");
          return placeholders[key];
        });
      };
      require(
        Array.isArray(config.scanner_args),
        "scanner_args must match the pinned scanner CLI",
      );
      const scannerEnv = { ...env };
      for (
        const [key, value] of Object.entries(object(config.scanner_env ?? {}))
      ) {
        require(
          !["HOME", "TMPDIR", "PATH", "DENO_DIR"].includes(key),
          "Cannot override fixture isolation",
        );
        scannerEnv[key] = expand(value);
      }
      if (config.deno_dir !== undefined) {
        require(
          typeof config.deno_dir === "string",
          "deno_dir must be an explicit offline cache",
        );
        scannerEnv.DENO_DIR = await Deno.realPath(config.deno_dir);
      }
      const stdout = await command(
        Deno.execPath(),
        [
          "run",
          "--cached-only",
          "--no-prompt",
          "--allow-read",
          `--allow-write=${work}`,
          "--allow-env",
          `--allow-net=127.0.0.1:${server.addr.port}`,
          `--allow-run=${consumer}`,
          scanner,
          ...config.scanner_args.map(expand),
        ],
        checkout,
        scannerEnv,
      );
      let report: ObjectValue;
      try {
        report = await readJson(placeholders.report);
      } catch (error) {
        if (!(error instanceof Deno.errors.NotFound)) throw error;
        report = object(JSON.parse(stdout));
      }
      const { summary, reproduced } = assertScanReport(report);
      require(
        await git(["status", "--porcelain"]) === "",
        "Scanner changed its pinned checkout",
      );
      require(
        await git(["rev-parse", "HEAD"]) === revision,
        "Scanner changed its public pin",
      );
      require(
        exports > 0 && unexpectedRequests === 0,
        "Scanner did not use only the authenticated fixture export",
      );
      console.log(JSON.stringify({
        sentinel_revision: revision,
        scanner_sha256: scannerDigest,
        gateway_revision: gatewayRevision,
        consumer_sha256: await digest(await Deno.readFile(consumer)),
        scanned: summary.scanned,
        replayable: summary.replayable,
        replayed: summary.replayed,
        counts: { reproduced: object(summary.counts).reproduced },
        class: reproduced.class,
        native_stream_chunks: nativeResults.stream.chunks_consumed,
        native_non_stream_chunks: nativeResults["non-stream"].chunks_consumed,
        authenticated_exports: exports,
      }));
    } finally {
      keyBytes.fill(0);
      await server.shutdown();
    }
  } finally {
    await Deno.remove(work, { recursive: true });
  }
}

Deno.test("synthetic metadata-v3 envelope authenticates the unchanged version-2 other MIME trace", async () => {
  const fixture = await readJson(
    new URL(
      "../../tests/fixtures/sentinel-other-mime-stream.json",
      import.meta.url,
    ),
  );
  const before = JSON.stringify(fixture);
  const { keyBytes, metadata, capture } = await makeCapture(
    fixture,
    "c".repeat(40),
    1_800_000_000_000,
  );
  const bytes = (value: string) => {
    require(/^[A-Za-z0-9_-]+$/.test(value), "Expected unpadded base64url");
    return Uint8Array.from(
      atob(value.replace(/-/g, "+").replace(/_/g, "/")),
      (char) => char.charCodeAt(0),
    );
  };
  require(
    base64url(new Uint8Array([251, 255])) === "-_8",
    "Base64url alphabet",
  );
  require(base64url(keyBytes).length === 43, "Replay key must be base64url");
  const decodedKey = bytes(base64url(keyBytes));
  require(
    decodedKey.length === 32 &&
      decodedKey.every((byte, index) => byte === keyBytes[index]),
    "Replay key round-trip",
  );
  const compressed = await crypto.subtle.decrypt(
    {
      name: "AES-GCM",
      iv: bytes(capture.manifest.iv),
      additionalData: encoder.encode(
        `uos-sentinel-replay-v1\0${capture.manifest.fingerprint}`,
      ),
    },
    await replayKey(keyBytes, "encryption"),
    bytes(capture.chunks[0]),
  );
  const plaintext = await new Response(
    new Blob([compressed]).stream().pipeThrough(
      new DecompressionStream("gzip"),
    ),
  ).arrayBuffer();
  const length = new DataView(plaintext).getUint32(0, false);
  const decoded = JSON.parse(decoder.decode(plaintext.slice(4, 4 + length)));
  require(
    JSON.stringify(decoded) === JSON.stringify(metadata),
    "Metadata round-trip failed",
  );
  require(
    decoder.decode(plaintext.slice(4 + length)) ===
      object(fixture.request).body,
    "Request body round-trip failed",
  );
  require(
    decoded.failure_signature ===
      failureSignature(object(decoded.client_observation)),
    "Failure signature must authenticate the full client observation",
  );
  const body = encoder.encode(String(object(fixture.request).body));
  require(
    capture.manifest.fingerprint ===
      await captureDigest(keyBytes, "fingerprint", decoded, body),
    "Fingerprint must authenticate the canonical request, signature and trace",
  );
  require(
    capture.manifest.case_group_digest ===
      await captureDigest(keyBytes, "case-group", decoded, body),
    "Case-group must authenticate the canonical request",
  );
  require(JSON.stringify(fixture) === before, "Stored trace was mutated");
  keyBytes.fill(0);
});

Deno.test("capture identities match canonical HKDF/HMAC known-answer vectors", async () => {
  const fixture = await readJson(
    new URL(
      "../../tests/fixtures/sentinel-other-mime-stream.json",
      import.meta.url,
    ),
  );
  const signature =
    '{"status":502,"stream":true,"completed":false,"terminal_type":"error","failure_kind":"read_error","framing_valid":true,"provider_route":"chatgpt_codex"}';
  require(
    failureSignature({ ...JSON.parse(signature), error_code: null }) ===
      signature,
    "Failure signature must match the canonical client observation fields",
  );
  const request = object(fixture.request);
  const body = encoder.encode(String(request.body));
  const metadata = {
    method: request.method,
    endpoint: request.endpoint,
    compatibility_headers: {},
    failure_signature: signature,
    upstream: fixture.upstream,
  };
  // Public test vector: key bytes 0..31, independently computed with RFC 5869
  // HKDF-SHA256 and HMAC-SHA256 over the native uint64-BE framed inputs.
  const key = Uint8Array.from({ length: 32 }, (_, index) => index);
  const fingerprint = await captureDigest(key, "fingerprint", metadata, body);
  const group = await captureDigest(key, "case-group", metadata, body);
  require(
    fingerprint ===
      "868334e5e6cfcf327024ece794f6cefc8ee2bd7415488b0513bd3cd31b314ffb",
    "Canonical fingerprint vector mismatch",
  );
  require(
    group ===
      "510d66a1ac3448f8a05447f66a8dffa92a8286e1636ade1aac999709339a8b3d",
    "Canonical case-group vector mismatch",
  );
  const changed = {
    ...metadata,
    upstream: { ...object(fixture.upstream), version: 1 },
  };
  require(
    await captureDigest(key, "fingerprint", changed, body) !== fingerprint,
    "Fingerprint must bind the upstream trace",
  );
  require(
    await captureDigest(key, "case-group", changed, body) === group,
    "Case-group must remain request-only",
  );
  key.fill(255);
  require(
    await captureDigest(key, "fingerprint", metadata, body) !== fingerprint &&
      await captureDigest(key, "case-group", metadata, body) !== group,
    "Both identities must be keyed",
  );
  key.fill(0);
});

Deno.test("scanner evidence requires all counters and reproduced/read_error", () => {
  const valid = {
    scanned: 1,
    replayable: 1,
    replayed: 1,
    counts: { reproduced: 1 },
    results: [{ verdict: "reproduced", class: "read_error" }],
  };
  assertScanReport(valid);
  for (
    const invalid of [{ ...valid, replayed: 0 }, { ...valid, results: [] }, {
      ...valid,
      counts: { reproduced: 0 },
    }]
  ) {
    let rejected = false;
    try {
      assertScanReport(invalid);
    } catch {
      rejected = true;
    }
    require(rejected, "Invalid scanner evidence was accepted");
  }
});

if (import.meta.main) {
  require(
    Deno.args.length === 1,
    "Usage: gateway-replay-scan-test.ts <integration-config.json>",
  );
  await run(await readJson(Deno.args[0]));
}
