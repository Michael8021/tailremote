/* How RouterPort.c reads what routers answer. */
#include "RouterPort.c"

#define CHECK(ok) do { if (!(ok)) { printf("FAIL line %d: %s\n", __LINE__, #ok); return 1; } } while (0)

int main(void)
{
    char out[64];
    CHECK(element("<IP>1.2.3.4</IP>", NULL, "IP", out, sizeof(out)) == 0 && strcmp(out, "1.2.3.4") == 0);
    CHECK(element("<IP xmlns:dt=\"urn:x\" dt:dt=\"string\"> 1.2.3.4 </IP>", NULL, "IP", out, sizeof(out)) == 0 && strcmp(out, "1.2.3.4") == 0);
    CHECK(element("<IPs>5</IPs><IP>6</IP>", NULL, "IP", out, sizeof(out)) == 0 && strcmp(out, "6") == 0);
    CHECK(element("<IP/><a>1</a>", NULL, "IP", out, sizeof(out)) != 0);
    CHECK(element("<IP a='b' /><a>1</a>", NULL, "IP", out, sizeof(out)) != 0);
    CHECK(element("<IP", NULL, "IP", out, sizeof(out)) != 0);
    CHECK(element("<IP>a b</IP>", NULL, "IP", out, sizeof(out)) != 0);
    CHECK(find_location("HTTP/1.1 200 OK\r\nST: x\r\nLocation:  http://1.2.3.4:5/d.xml \r\n\r\n", out, sizeof(out)) == 0 && strcmp(out, "http://1.2.3.4:5/d.xml") == 0);
    CHECK(find_location("\r\nLOCATION:http://a/\r\n", out, sizeof(out)) == 0 && strcmp(out, "http://a/") == 0);
    CHECK(find_location("\r\n\r\n", out, sizeof(out)) != 0); /* This one used to go round for ever. */
    CHECK(find_location("LOCATION: http://a/", out, 4) != 0);
    puts("PASS");
    return 0;
}
