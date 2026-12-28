/* qemuga_test.c — host golden test for the guest-agent JSON/base64 helpers. */
#include <stdio.h>
#include <string.h>

#include "../user/qemuga_proto.c"

static int fails;
#define CHECK(cond) do { \
  if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } \
} while (0)

int main(void) {
  struct jval v;

  CHECK(json_parse("{\"execute\":\"guest-ping\"}", &v));
  CHECK(v.type == J_OBJ);
  struct jval *e = json_get(&v, "execute");
  CHECK(e && e->type == J_STR && strcmp(e->str, "guest-ping") == 0);
  CHECK(!json_get(&v, "missing"));

  CHECK(json_parse("{\"execute\":\"guest-sync-delimited\",\"arguments\":{\"id\":12348},\"id\":\"pid8\"}", &v));
  struct jval *args = json_get(&v, "arguments");
  long long id = 0;
  struct jval *idj = json_get(args, "id");
  CHECK(idj && idj->type == J_NUM);
  if (idj) id = idj->num;
  CHECK(id == 12348);
  struct jval *rid = json_get(&v, "id");
  CHECK(rid && rid->type == J_STR && strcmp(rid->str, "pid8") == 0);

  CHECK(json_parse("{\"a\":[1,true,false,null,\"x\\n\\\"y\\\"\",-42]}", &v));
  struct jval *a = json_get(&v, "a");
  CHECK(a && a->type == J_ARR && a->n == 6);
  CHECK(json_at(a, 0)->num == 1);
  CHECK(json_at(a, 1)->boolean == 1);
  CHECK(json_at(a, 2)->boolean == 0);
  CHECK(json_at(a, 3)->type == J_NULL);
  CHECK(json_at(a, 4)->type == J_STR && strcmp(json_at(a, 4)->str, "x\n\"y\"") == 0);
  CHECK(json_at(a, 5)->num == -42);

  CHECK(!json_parse("{\"a\":}", &v));
  CHECK(!json_parse("{\"a\":1} trailing", &v));
  CHECK(!json_parse("[1,2", &v));

  CHECK(json_parse("\"\\u0041\\u00e9\"", &v));
  CHECK(v.type == J_STR && strcmp(v.str, "A\xc3\xa9") == 0);

  char enc[128];
  unsigned char dec[128];
  const char *msg = "hello guest agent";
  int en = b64_encode((const unsigned char *)msg, (int)strlen(msg), enc, (int)sizeof enc);
  CHECK(en == 24 && strcmp(enc, "aGVsbG8gZ3Vlc3QgYWdlbnQ=") == 0);
  int dn = b64_decode(enc, en, dec, (int)sizeof dec);
  CHECK(dn == (int)strlen(msg) && memcmp(dec, msg, (size_t)dn) == 0);
  CHECK(b64_decode("aGVsbG8=", 8, dec, (int)sizeof dec) == 5);
  CHECK(b64_decode("!!!!", 4, dec, (int)sizeof dec) == -1);
  CHECK(b64_encode((const unsigned char *)msg, (int)strlen(msg), enc, 4) == -1);

  char sb[128];
  struct sbuf b;
  sb_reset(&b, sb, (int)sizeof sb);
  sb_puts(&b, "{\"s\":");
  sb_json_str(&b, "a\"b\nc");
  sb_puts(&b, ",\"n\":");
  sb_putll(&b, -1234567890123LL);
  sb_putc(&b, '}');
  CHECK(!b.ovf);
  CHECK(strcmp(sb, "{\"s\":\"a\\\"b\\nc\",\"n\":-1234567890123}") == 0);

  sb_reset(&b, sb, (int)sizeof sb);
  sb_b64(&b, (const unsigned char *)"abc", 3);
  CHECK(strcmp(sb, "YWJj") == 0);

  if (fails) {
    printf("qemuga_test: %d FAILED\n", fails);
    return 1;
  }
  printf("qemuga_test: PASS\n");
  return 0;
}
