// Links: tests/cluster_w04c1_headers_test.cpp (plus src/rt/*.cpp, which unit.sh adds)
// Phase A gate of the w04c1 cycle cluster (cpp/gateway/docs/PORT-NOTES.md, "Cycle clusters"): all
// 60 cluster headers (PA1, PA2, PA3, including the two provider *_fwd.hpp headers) compile
// together in one translation unit, top of the header DAG first, and their load-time constants
// initialise and link without any module implementation.
#include "uos/provider/capacity.hpp"
#include "uos/provider/capacity_analytics.hpp"
#include "uos/provider/claude_capacity_history.hpp"
#include "uos/provider/claude_capacity_rollups.hpp"
#include "uos/provider/capacity_contract.hpp"
#include "uos/provider/claude_code_usage.hpp"
#include "uos/codex/responses_operations.hpp"
#include "uos/codex/responses_runners.hpp"
#include "uos/metered_quota.hpp"
#include "uos/provider/claude_code.hpp"
#include "uos/provider/surplus_claude_chat_request.hpp"
#include "uos/codex/index.hpp"
#include "uos/codex/responses_state.hpp"
#include "uos/deepseek/responses.hpp"
#include "uos/provider/lithos_rate_limits.hpp"
#include "uos/provider/metered.hpp"
#include "uos/provider/surplus.hpp"
#include "uos/provider/surplus_claude_request.hpp"
#include "uos/codex/dispatch.hpp"
#include "uos/deepseek/index.hpp"
#include "uos/openai_telemetry.hpp"
#include "uos/provider/cerebras.hpp"
#include "uos/provider/lithos.hpp"
#include "uos/provider/presentation.hpp"
#include "uos/api_key_policy.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/claude_code_quota.hpp"
#include "uos/provider/health.hpp"
#include "uos/authority/native_api_key_policy.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/auth/local_development_key.hpp"
#include "uos/codex/account_routing.hpp"
#include "uos/codex/banked_reset_pool.hpp"
#include "uos/codex/banked_reset_submission.hpp"
#include "uos/codex/native_auth.hpp"
#include "uos/codex/routing_serial.hpp"
#include "uos/provider/claude_code_credentials.hpp"
#include "uos/codex/auth.hpp"
#include "uos/codex/auth_refresh.hpp"
#include "uos/codex/banked_reset.hpp"
#include "uos/codex/banked_reset_claim.hpp"
#include "uos/codex/capacity_routing.hpp"
#include "uos/codex/experiment.hpp"
#include "uos/codex/overage_settings.hpp"
#include "uos/codex/rate_limit_429.hpp"
#include "uos/codex/reset_settings.hpp"
#include "uos/codex/routing_evaluation.hpp"
#include "uos/codex/routing_mutations.hpp"
#include "uos/models/codex_models_fetch.hpp"
#include "uos/paid_fallback/index.hpp"
#include "uos/paid_fallback/ledger_admission.hpp"
#include "uos/paid_fallback/ledger_backfill.hpp"
#include "uos/paid_fallback/ledger_settlement.hpp"
#include "uos/provider/capacity_events.hpp"
#include "uos/provider/capacity_history.hpp"
#include "uos/provider/capacity_parse.hpp"
#include "uos/provider/claude_code_fwd.hpp"
#include "uos/provider/claude_code_usage_fwd.hpp"
#include "uos/provider/selection.hpp"
#include "uos/request_policy.hpp"

#include "uos/rt/test.hpp"

TEST("w04c1 cluster headers compile together and their constants initialise") {
  namespace provider = uos::provider;
  const auto& presentations = provider::presentation::PROVIDER_PRESENTATION;
  const auto& roster = provider::selection::SELECTABLE_PROVIDER_IDS;
  EXPECT_EQ(presentations.size(), roster.size());
  for (const auto id : roster) EXPECT(presentations.has(id));
  EXPECT(uos::provider::capacity_contract::SHA256_HEX.test(std::string(64, 'f')));
}
