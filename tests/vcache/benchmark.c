/* Standalone origin, production Tizen HTTP video cache, and reading client.
   All traffic stays on 127.0.0.1 on this machine. */
#undef NDEBUG
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#define SB_TPK 1
static int sbh_newer(void) { return 1; }
#define net_pipe_new native_new
#define net_pipe_run native_run
#include "core/net.c"
#undef net_pipe_run
#undef net_pipe_new
#include "core/vcache.h"
#include "core/profiles.h"
#include "core/store.h"
#include "core/usb.h"

#define MIB (1024 * 1024)
#define PACKET 65536
#define TARGET (64 * MIB)
#define SAMPLE_COUNT (TARGET / PACKET)
#define TOTAL 90000000000LL
#define DURATION 8700.
#define PREBUFFER 500.
#define REQUEST_LATENCY 50.
#define URL "http://edge.torbox.app/media"
static const char *root;
static struct curl_slist *mapping;
static int stall_ms, per_connection, cap, server_fd;
static atomic_int writes, requests, connections, active, peak_active;
static atomic_llong emitted;
static double last_global;
static pthread_mutex_t pacing = PTHREAD_MUTEX_INITIALIZER;
static double clock_ms(void) {
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return ts.tv_sec * 1000. + ts.tv_nsec / 1e6;
}
static void until(double at) {
    long long ns = (long long)(at * 1e6);
    struct timespec ts = {ns / 1000000000LL, ns % 1000000000LL};
    int rc;
    do rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL); while (rc == EINTR);
    assert(rc == 0);
}
ssize_t __real_write(int, const void *, size_t);
ssize_t __wrap_write(int fd, const void *p, size_t n) {
    /* Simulate synchronous flash latency, excluding small index writes. */
    if (n >= VCS_BLOCK) {
        atomic_fetch_add(&writes, 1);
        if (stall_ms) until(clock_ms() + stall_ms);
    }
    return __real_write(fd, p, n);
}
const char *sb_user_id(void) { return "fixture"; }
const char *profiles_active(void) { return "fixture"; }
const char *sb_stream_transport(const char *name) { return "https://torbox.app"; }
static char benchGen[64] = "benchgen1", benchMig[8] = "1";
const char *store_root_get(const char *k, const char *def) {
  if (!strcmp(k, "videoCache")) return "1024";
  if (!strcmp(k, "vcacheClearGen")) return benchGen;
  if (!strcmp(k, "vcacheUsbMigrated")) return benchMig;
  return def;
}
void store_root_set(const char *k, const char *v) {
  if (!strcmp(k, "vcacheClearGen") && v) snprintf(benchGen, sizeof benchGen, "%s", v);
  else if (!strcmp(k, "vcacheUsbMigrated") && v) snprintf(benchMig, sizeof benchMig, "%s", v);
}
void store_flush(void) {}
int usb_drive(UsbDrive *out) {
  if (!root) return 0;
  if (out) { memset(out, 0, sizeof *out); snprintf(out->mnt, sizeof out->mnt, "%s", root); out->freeMb = 4096; out->totalMb = 8192; }
  return 1;
}
unsigned usb_serial(void) { return 1; }
const char *store_data_dir(void) { return root; }
long long store_free_bytes(void) {
    struct statvfs v;
    return statvfs(root, &v) ? -1 : (long long)v.f_bavail * v.f_frsize;
}
NetPipe *net_pipe_new(void) {
    NetPipe *p = native_new(); assert(p);
    assert(!f_easy_setopt(p->c, CURLOPT_FOLLOWLOCATION, 0L));
    assert(!f_easy_setopt(p->c, CURLOPT_PROXY, ""));
    assert(!f_easy_setopt(p->c, CURLOPT_CONNECT_TO, mapping));
    return p;
}
int net_pipe_run(NetPipe *p,const char *url,const char *hdr,NetHdrSink hs,
                 NetSink sink,void *ud,char *effective,size_t max) {
    assert(!strcmp(url, URL));
    return native_run(p, url, hdr, hs, sink, ud, effective, max);
}
static struct sockaddr_in addr(unsigned short port) {
    return (struct sockaddr_in){.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK),.sin_port=htons(port)};
}
static int exact(int fd, void *p, size_t n, int output) {
    unsigned char *d = p;
    while (n) {
        ssize_t v = output ? send(fd, d, n, MSG_NOSIGNAL) : recv(fd, d, n, 0);
        if (v < 0 && errno == EINTR) continue;
        if (v <= 0) return 0;
        n -= (size_t)v; d += v;
    }
    return 1;
}
static int header(int fd, char *out, size_t size) {
    /* Avoid consuming any part of the payload. */
    for (size_t i=0;i+1<size;i++) {
        if (!exact(fd, out+i, 1, 0)) return 0;
        if (i >= 3 && !memcmp(out+i-3, "\r\n\r\n",4)) {
            out[i+1] = 0; return 1;
        }
    }
    return 0;
}
/* A unique 64-bit word at every aligned offset, including beyond 4 GiB. */
static inline uint64_t word(uint64_t index) {
    return index * UINT64_C(0x9e3779b97f4a7c15) + UINT64_C(0x243f6a8885a308d3);
}
static int response(int fd, long long first, long long end, double *last) {
    assert(first>=0 && first<end && end<=TOTAL);
    atomic_fetch_add(&requests, 1);
    until(clock_ms()+REQUEST_LATENCY);
    char h[512];
    int n = snprintf(h,sizeof h,
        "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %lld-%lld/%lld\r\n"
        "Content-Length: %lld\r\nContent-Type: video/x-matroska\r\nETag: \"v1\"\r\n"
        "Cache-Control: private, max-age=180\r\nConnection: keep-alive\r\n\r\n",
        first,end-1,TOTAL,end-first);
    if (!exact(fd,h,n,1)) return 0;
    uint64_t buf[PACKET/8+1];
    for (long long i=first; i<end; i+=PACKET) {
        int size = end-i>PACKET ? PACKET : (int)(end-i);
        int skip = i % 8;
        for (int j=0;j<(size+skip+7)/8;j++) buf[j] = word(i/8+j);
        /* Token bucket with at most one packet's credit. The default fixture
           shares this budget across all connections. */
        double *budget = per_connection ? last : &last_global;
        pthread_mutex_lock(&pacing);
        double now = clock_ms();
        double due = *budget = fmax(*budget, now - 5.) + size * 8. / (cap * 1000.);
        pthread_mutex_unlock(&pacing);
        if (due > now) until(due);
        if (!exact(fd,(unsigned char*)buf+skip,size,1)) return 0;
        atomic_fetch_add(&emitted, size);
    }
    return 1;
}
static void *connection(void *arg) {
    int fd=(int)(intptr_t)arg;
    double last=0;
    char h[4096];
    while (header(fd,h,sizeof h)) {
        long long from=0, to=0;
        char *range=strcasestr(h,"\r\nRange:");
        assert(range && sscanf(range,"\r\nRange: bytes=%lld-%lld",&from,&to)==2);
        int running = atomic_fetch_add(&active,1)+1;
        int prior = atomic_load(&peak_active);
        while (running>prior && !atomic_compare_exchange_weak(&peak_active,&prior,running)) {}
        int ok = response(fd,from,to+1,&last);
        atomic_fetch_sub(&active,1);
        if (!ok || strcasestr(h,"Connection: close")) break;
    }
    close(fd); atomic_fetch_sub(&connections,1);
    return NULL;
}
static void *origin(void *arg) {
    for (;;) {
        int fd = accept(server_fd,NULL,NULL);
        if (fd < 0 && errno == EINTR) continue;
        if (fd < 0) break;
        int yes=1;
        assert(!setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes));
        atomic_fetch_add(&connections,1);
        pthread_t t;
        assert(!pthread_create(&t,NULL,connection,(void*)(intptr_t)fd));
        assert(!pthread_detach(t));
    }
    return NULL;
}
static int cmp(const void *a,const void *b) {
    double x=*(const double *)a,y=*(const double *)b;
    return (x>y)-(x<y);
}
int main(int argc,char **argv) {
    assert(argc==5);
    char temp[1024];
    int z=snprintf(temp,sizeof temp,"%s/measurement-XXXXXX",argv[1]);
    assert(z>0 && (size_t)z<sizeof temp);
    root=mkdtemp(temp); assert(root);
    stall_ms=atoi(argv[2]); per_connection=atoi(argv[3]); int direct=atoi(argv[4]);
    cap=per_connection?48:96;
    signal(SIGPIPE,SIG_IGN); alarm(60);
    server_fd=socket(AF_INET,SOCK_STREAM,0); assert(server_fd>=0);
    struct sockaddr_in bind_addr=addr(0);
    socklen_t alen=sizeof bind_addr;
    assert(!bind(server_fd,(struct sockaddr*)&bind_addr,alen));
    assert(!getsockname(server_fd,(struct sockaddr*)&bind_addr,&alen));
    assert(!listen(server_fd,12));
    pthread_t server;
    assert(!pthread_create(&server,NULL,origin,NULL));
    unsigned short port=ntohs(bind_addr.sin_port);
    char path[161]="/local.mkv";
    Stream st={0};
    if (!direct) {
        assert(resolve() && !f_global_init(CURL_GLOBAL_ALL));
        share_start();
        char target[128];
        snprintf(target,sizeof target,"::127.0.0.1:%hu",port);
        mapping=f_slist_append(NULL,target); assert(mapping);
        strcpy(st.url,URL); strcpy(st.addon,"fixture"); strcpy(st.filename,"local.mkv");
        vcache_init(); vcache_clear(1);
        int done;
        while (!(done=vcache_clear_result())) usleep(5000);
        assert(done==1);
    }
    double start=clock_ms();
    if (!direct) {
        VcacheUrls urls;
        assert(vcache_open(&st,"fixture","movie",0,&urls));
        assert(sscanf(urls.play,"http://127.0.0.1:%hu%160s",&port,path)==2);
    }
    int fd=socket(AF_INET,SOCK_STREAM,0); assert(fd>=0);
    struct sockaddr_in loop=addr(port);
    assert(!connect(fd,(struct sockaddr*)&loop,sizeof loop));
    char req[512];
    int n=snprintf(req,sizeof req,
        "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%hu\r\nRange: bytes=0-%d\r\nConnection: close\r\n\r\n",
        path,port,TARGET-1);
    assert(exact(fd,req,n,1));
    char hdr[4096];
    assert(header(fd,hdr,sizeof hdr) && strstr(hdr,"HTTP/1.1 206 "));
    assert(strstr(hdr,"Content-Range: bytes 0-67108863/90000000000\r\n"));
    assert(strstr(hdr,"Content-Length: 67108864\r\n"));
    uint64_t packet[PACKET/8];
    double stamp[SAMPLE_COUNT], gaps[SAMPLE_COUNT-1], under=0;
    int over50=0, over100=0, under_n=0;
    for (int i=0; i<SAMPLE_COUNT; i++) {
        assert(exact(fd,packet,sizeof packet,0));
        stamp[i]=clock_ms();
        for (int j=0; j<PACKET/8; j++) assert(packet[j]==word(((long long)i*PACKET)/8+j));
        if (i) {
            double gap=gaps[i-1]=stamp[i]-stamp[i-1];
            over50+=gap>=50; over100+=gap>=100;
            double deficit=stamp[i]-stamp[0]-PREBUFFER-(double)i*PACKET*1000*DURATION/TOTAL;
            if (deficit>under) { under=deficit; under_n++; }
        }
    }
    double stop=stamp[SAMPLE_COUNT-1];
    int reqs=atomic_load(&requests);
    long long sent=atomic_load(&emitted);
    close(fd);
    VcacheStats s={0};
    if (!direct) {
        assert(vcache_stats(&s) && s.ready && !s.restored && !s.error);
        vcache_background(1); vcache_close();
        vcache_clear(1);
        int done;
        while (!(done=vcache_clear_result())) usleep(5000);
        assert(done==1);
        vcache_shutdown(); f_slist_free_all(mapping);
        assert(atomic_load(&writes)>=TARGET/VCS_BLOCK);
    }
    shutdown(server_fd,SHUT_RDWR);
    assert(!pthread_join(server,NULL));
    close(server_fd);
    while (atomic_load(&connections)) usleep(5000);
    qsort(gaps,SAMPLE_COUNT-1,sizeof(double),cmp);
    printf("{\"cap_mbps\":%d,\"per_connection\":%d,\"delay_ms\":%d,\"bytes_verified\":%d,"
           "\"first_ms\":%.3f,\"ready_ms\":%.3f,\"total_ms\":%.3f,\"full_mbps\":%.3f,"
           "\"body_mbps\":%.3f,\"peak_gap_ms\":%.3f,\"gaps100\":%d,\"gaps50\":%d,"
           "\"p99_ms\":%.3f,\"underrun_ms\":%.3f,\"deficit_increases\":%d,"
           "\"requests\":%d,\"peak_active\":%d,\"bytes_sent\":%lld,\"full_writes\":%d}\n",
           cap,per_connection,stall_ms,TARGET,stamp[0]-start,s.readyMs,stop-start,
           TARGET*8./1000/(stop-start),(TARGET-PACKET)*8./1000/(stop-stamp[0]),
           gaps[SAMPLE_COUNT-2],over100,over50,gaps[(int)ceil(.99*(SAMPLE_COUNT-1))-1],
           under,under_n,reqs,atomic_load(&peak_active),sent,atomic_load(&writes));
    return 0;
}
