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

function base64(bytes: Uint8Array): string {
  return btoa(String.fromCharCode(...bytes));
}

async function digest(bytes: Uint8Array<ArrayBuffer>): Promise<string> {
  const hash = new Uint8Array(await crypto.subtle.digest("SHA-256", bytes));
  return Array.from(hash, (byte) => byte.toString(16).padStart(2, "0")).join(
    "",
  );
}

async function encryptionKey(
  bytes: Uint8Array<ArrayBuffer>,
): Promise<CryptoKey> {
  const material = await crypto.subtle.importKey("raw", bytes, "HKDF", false, [
    "deriveKey",
  ]);
  return await crypto.subtle.deriveKey(
    {
      name: "HKDF",
      hash: "SHA-256",
      salt: encoder.encode("uos-sentinel-replay-v1"),
      info: encoder.encode("encryption"),
    },
    material,
    { name: "AES-GCM", length: 256 },
    false,
    ["encrypt", "decrypt"],
  );
}

async function makeCapture(fixture: ObjectValue, gitSha: string, now: number) {
  const request = object(fixture.request);
  const expected = object(fixture.expected);
  const body = encoder.encode(String(request.body));
  const bodyDigest = await digest(body);
  const metadata = {
    version: 3,
    captured_at_ms: now,
    endpoint: request.endpoint,
    method: request.method,
    content_type: request.contentType,
    compatibility_headers: {},
    failure_signature: JSON.stringify({
      status: expected.status,
      failure_kind: "read_error",
    }),
    observation: {
      status: expected.status,
      stream: true,
      completed: false,
      terminal_type: "error",
      failure_kind: "read_error",
      synthetic_terminal_type: null,
      provider_route: "chatgpt_codex",
    },
    client_observation: {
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
    },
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
  const fingerprint = await digest(plaintext);
  const additionalData = encoder.encode(
    `uos-sentinel-replay-v1\0${fingerprint}`,
  );
  const ciphertext = new Uint8Array(
    await crypto.subtle.encrypt(
      { name: "AES-GCM", iv, additionalData },
      await encryptionKey(keyBytes),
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
        case_group_digest: bodyDigest,
        captured_at_ms: now,
        expires_at_ms: now + 48 * 60 * 60 * 1000,
        algorithm: "AES-256-GCM",
        compression: "gzip",
        iv: base64(iv),
        chunk_count: 1,
        ciphertext_bytes: ciphertext.length,
        request_id: metadata.request_id,
      },
      chunks: [base64(ciphertext)],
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
        replay_key: base64(keyBytes),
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
  const bytes = (value: string) =>
    Uint8Array.from(atob(value), (char) => char.charCodeAt(0));
  const compressed = await crypto.subtle.decrypt(
    {
      name: "AES-GCM",
      iv: bytes(capture.manifest.iv),
      additionalData: encoder.encode(
        `uos-sentinel-replay-v1\0${capture.manifest.fingerprint}`,
      ),
    },
    await encryptionKey(keyBytes),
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
  require(JSON.stringify(fixture) === before, "Stored trace was mutated");
  keyBytes.fill(0);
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
