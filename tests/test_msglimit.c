/* Regression tests for the daily message-limit enforcement in
 * srcs/mod/msglimit.c.
 *
 * The tests link against the real Concord headers but stub every Discord
 * call, and use an in-memory SQLite database. No bot token or network
 * connection is required. Run with: make test
 */
#include "mod/msglimit.h"
#include "utils/utils.h"

#include <assert.h>
#include <sqlite3.h>
#include <stdio.h>
#include <time.h>

static sqlite3 *db;
static int deletes, creates;

static struct discord_user author = {.id = 42, .bot = 0};
static struct discord_user bot_author = {.id = 43, .bot = 1};
static struct discord_attachments attachments = {.size = 1};
static struct discord_users mentions = {.size = 0};

/* Provided by srcs/mod/msglimit.c's dependencies; stubbed here so the test
 * can link without the rest of the bot. */
sqlite3 *customcom_get_db(void) { return db; }
UserCtx get_ctx_from_message(const struct discord_message *event) {
  (void)event;
  return (UserCtx){0};
}
bool check_perm_byrole(const UserCtx *ctx, u64snowflake ids[], int size) {
  (void)ctx;
  (void)ids;
  (void)size;
  return true;
}
CCORDcode discord_create_message(struct discord *client, u64snowflake channel,
                                struct discord_create_message *params,
                                struct discord_ret_message *ret) {
  (void)client;
  (void)channel;
  (void)params;
  (void)ret;
  ++creates;
  return CCORD_OK;
}
CCORDcode discord_delete_message(struct discord *client, u64snowflake channel,
                                u64snowflake id,
                                struct discord_delete_message *params,
                                struct discord_ret *ret) {
  (void)client;
  (void)channel;
  (void)id;
  (void)params;
  (void)ret;
  ++deletes;
  return CCORD_OK;
}

static void sql(const char *query) {
  assert(sqlite3_exec(db, query, NULL, NULL, NULL) == SQLITE_OK);
}

static int scalar(const char *query) {
  sqlite3_stmt *stmt;
  assert(sqlite3_prepare_v2(db, query, -1, &stmt, NULL) == SQLITE_OK);
  int result = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : 0;
  sqlite3_finalize(stmt);
  return result;
}

static int text_count(void) {
  return scalar("SELECT COALESCE(SUM(text_count), 0) FROM msglimit_counts");
}
static int media_count(void) {
  return scalar("SELECT COALESCE(SUM(media_count), 0) FROM msglimit_counts");
}

static void reset(int text_limit, int media_limit) {
  sql("DELETE FROM msglimit_settings; DELETE FROM msglimit_counts;"
      "DELETE FROM msglimit_counted;");
  char q[256];
  snprintf(q, sizeof q,
           "INSERT INTO msglimit_settings VALUES (1, 42, %d, %d);",
           text_limit, media_limit);
  sql(q);
  deletes = creates = 0;
}

/* Noon UTC on the given day (days_ago = 0 -> today), with a unique sequence. */
static u64snowflake day_snowflake(int seq, int days_ago) {
  time_t now = time(NULL);
  u64unix_ms base =
      (u64unix_ms)((now - (time_t)days_ago * 86400) / 86400 * 86400 + 43200) *
      1000;
  return ((base - 1420070400000ULL) << 22) + (u64snowflake)seq;
}

static struct discord_message make_msg(u64snowflake id, bool media) {
  struct discord_message m = {
      .id = id,
      .channel_id = 2,
      .guild_id = 1,
      .author = &author,
      .content = "hello",
      .attachments = media ? &attachments : NULL,
      .mentions = &mentions,
  };
  return m;
}

/* A media message counted on MESSAGE_CREATE must not be counted again when
 * Discord fires MESSAGE_UPDATE for it, and must not be deleted by the update. */
static void test_media_not_double_counted(void) {
  reset(0, 1);
  struct discord_message m = make_msg(day_snowflake(1, 0), true);

  assert(msglimit_enforce(NULL, &m) == false);
  assert(deletes == 0);
  assert(media_count() == 1);

  /* MESSAGE_UPDATE for the same message: counted once, not deleted. */
  msglimit_enforce_edit(NULL, &m);
  assert(deletes == 0);
  assert(media_count() == 1);

  /* Repeated updates still do not re-count or delete. */
  msglimit_enforce_edit(NULL, &m);
  msglimit_enforce_edit(NULL, &m);
  assert(deletes == 0);
  assert(media_count() == 1);
  printf("ok - media message not double-counted on update\n");
}

/* Edits must not consume the daily allowance: with a media limit of 1, the
 * single allowed media message survives edits instead of being deleted. */
static void test_edits_do_not_consume_quota(void) {
  reset(0, 1);
  struct discord_message m = make_msg(day_snowflake(2, 0), true);
  msglimit_enforce_edit(NULL, &m);
  assert(deletes == 0);
  assert(media_count() == 1);
  msglimit_enforce_edit(NULL, &m);
  assert(deletes == 0);
  assert(media_count() == 1);
  printf("ok - edits do not consume quota\n");
}

/* Text limit still enforces: the (limit+1)-th message is deleted. */
static void test_text_limit_enforced(void) {
  reset(2, 0);
  struct discord_message a = make_msg(day_snowflake(3, 0), false);
  struct discord_message b = make_msg(day_snowflake(4, 0), false);
  struct discord_message c = make_msg(day_snowflake(5, 0), false);

  assert(msglimit_enforce(NULL, &a) == false);
  assert(msglimit_enforce(NULL, &b) == false);
  assert(deletes == 0);
  assert(text_count() == 2);

  assert(msglimit_enforce(NULL, &c) == true);
  assert(deletes == 1);
  assert(text_count() == 3);
  printf("ok - text limit enforced at the boundary\n");
}

/* A message first counted as text, then edited to add media, is counted once
 * per bucket without being deleted while under either limit. */
static void test_text_then_edit_to_media(void) {
  reset(1, 1);
  struct discord_message m = make_msg(day_snowflake(6, 0), false);

  assert(msglimit_enforce(NULL, &m) == false);
  assert(text_count() == 1);
  assert(deletes == 0);

  /* Edit adds an attachment: now media, counted once in the media bucket. */
  m.attachments = &attachments;
  msglimit_enforce_edit(NULL, &m);
  assert(deletes == 0);
  assert(text_count() == 1);
  assert(media_count() == 1);

  /* Further edits do not re-count the media bucket. */
  msglimit_enforce_edit(NULL, &m);
  assert(media_count() == 1);
  assert(deletes == 0);
  printf("ok - text->media edit counts each bucket once\n");
}

/* A command message is seen by both the message-create fallback and the
 * guarded command path; it must be counted only once. */
static void test_command_seen_twice_counted_once(void) {
  reset(1, 0);
  struct discord_message m = make_msg(day_snowflake(7, 0), false);

  assert(msglimit_enforce(NULL, &m) == false);
  assert(msglimit_enforce(NULL, &m) == false);
  assert(deletes == 0);
  assert(text_count() == 1);
  printf("ok - command seen twice counted once\n");
}

/* Editing an older message must not spend today's allowance. */
static void test_old_edit_ignored(void) {
  reset(0, 1);
  struct discord_message m = make_msg(day_snowflake(8, 10), true);
  msglimit_enforce_edit(NULL, &m);
  assert(deletes == 0);
  assert(media_count() == 0);
  printf("ok - old message edit does not spend today's budget\n");
}

/* Bot messages are exempt from limits. */
static void test_bot_exempt(void) {
  reset(1, 0);
  struct discord_message m = make_msg(day_snowflake(9, 0), false);
  m.author = &bot_author;
  assert(msglimit_enforce(NULL, &m) == false);
  assert(deletes == 0);
  assert(text_count() == 0);
  printf("ok - bot messages are exempt\n");
}

/* A limit of 0 disables enforcement. */
static void test_disabled_limit(void) {
  reset(0, 0);
  struct discord_message m = make_msg(day_snowflake(10, 0), false);
  assert(msglimit_enforce(NULL, &m) == false);
  assert(deletes == 0);
  assert(text_count() == 0);
  printf("ok - zero limit disables enforcement\n");
}

int main(void) {
  assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
  msglimit_db_init();

  test_media_not_double_counted();
  test_edits_do_not_consume_quota();
  test_text_limit_enforced();
  test_text_then_edit_to_media();
  test_command_seen_twice_counted_once();
  test_old_edit_ignored();
  test_bot_exempt();
  test_disabled_limit();

  sqlite3_close(db);
  printf("all msglimit tests passed\n");
  return 0;
}
