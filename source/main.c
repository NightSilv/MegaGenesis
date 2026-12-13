/*
 * MegaGenesis v0.3.5 - emulador de SNES con netplay 1 vs 1 y 2 vs 2 para PS3
 *   PSL1GHT + nucleo libretro Snes9x 2010
 *
 * Se construye sobre la estructura de red de NesNet (copia: NesNet no se toca):
 *   - Lockstep con retraso fijo (delay) sobre TCP, sin servidor, conexion directa host <-> cliente.
 *   - El host crea la sala y recibe un CODIGO NUMERICO de 10 digitos (su IP publica; el puerto sale de config.txt).
 *   - 2 vs 2: cada PS3 aporta 2 mandos locales; el host = jugadores 1 y 2, el que se une = jugadores 3 y 4.
 *     El nucleo recibe un multitap en el puerto 2 (Super Bomberman 3, etc.).
 *   - Los juegos con chip Super FX se cargan desde la v0.3.4 (antes se rechazaban).
 *   - v0.3.5: capturas con L2 (PNG comprimido), visor de capturas (borrar / copiar a USB) y trucos en SOLO.
 *   - v0.3.6: la captura se guarda en un hilo aparte (el juego ya no se detiene al apretar L2; en online el otro tampoco espera).
 *   - v0.3.7: visor de capturas: R1 marca/desmarca, cuadrado borra las marcadas (o la actual), triangulo copia las marcadas (o todas).
 *
 * Se compila de 2 formas:
 *   -DNESNET_PS3   -> aplicacion real para PS3
 *   -DNESNET_HOST  -> version de pruebas para PC (sin video, mando simulado)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <ctype.h>

#include "libretro.h"

#ifdef NESNET_PS3
#include <ppu-types.h>
#include <malloc.h>
#include <sys/process.h>
#include <sys/thread.h>
#include <sys/systime.h>
#include <io/pad.h>
#include <rsx/rsx.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>
#include <audio/audio.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <net/net.h>
#include <net/netdb.h>
#include <net/netctl.h>
#include <sysmodule/sysmodule.h>
#include <netinet/in.h>
SYS_PROCESS_PARAM(1001, 0x100000);
int closesocket(int s);      /* definida en libnet, pero sin prototipo en las cabeceras */
#else
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <poll.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#define closesocket close
#endif

#ifndef TCP_NODELAY
#define TCP_NODELAY 1
#endif

/* ------------------------------------------------------------------ */
/* Constantes                                                          */
/* ------------------------------------------------------------------ */
#define DEFAULT_PORT   7781        /* NesNet 7777, SilverSky 7778, Katari 7779: asi conviven en la misma red */
#define SCR_W          320
#define SCR_H          240
#define RING           64
#define MSG_SIZE       20
#define NO_FRAME       0xFFFFFFFFu

/* Modos de juego (el menu y config.txt devuelven siempre estos valores) */
#define MODE_SOLO      0
#define MODE_HOST      1
#define MODE_JOIN      2
#define MODE_ROM       3      /* v1.7: opcion "ELEGIR ROM" del menu (no es un modo de juego) */
#define MODE_OPT       5      /* v1.8.2: opcion "OPCIONES" del menu (pantalla y mandos; no es un modo de juego) */
#define MODE_HOST1     6      /* v0.2: CREAR SALA 1 VS 1 (host = mando 1) */
#define MODE_JOIN1     7      /* v0.2: UNIRSE A SALA 1 VS 1 (el que se une = mando 2) */

/* Version del protocolo de MegaGenesis. NesNet usa 3 y 4: si alguien mezcla programas, el saludo se rechaza. */
/* v0.2.7: suben a 0x5311 / 0x5312 porque aparece el mensaje M_STATE (estado guardado del host + bloque de datos): una v0.2.6 y una
 * v0.2.7 se rechazan en el saludo en vez de desincronizarse. */
/* v0.3.3: suben a 0x5321 / 0x5322 porque la huella (hash) de la imagen cambia: una v0.3.2 y una v0.3.3 se rechazan en el saludo */
/* v0.3.9: suben a 0x5323 / 0x5324 porque aparecen los mensajes M_PADS ("2 EN MANDO 1") y M_GAME (cambio de juego del host): una v0.3.8 y
 * una v0.3.9 se rechazan en el saludo en vez de desincronizarse. */
#define PROTO_VER4     0x5333
#define PROTO_VER2     0x5334   /* v0.2: 1 vs 1 (un 2 vs 2 y un 1 vs 1 se rechazan entre si en el saludo) */

/* v1.7: selector de ROMs. Las ROMs van en USRDIR/roms/ y se reconocen por su cabecera, no por el nombre */
#define ROM_MAX        256
#define ROM_NAMELEN    96

/* Botones SNES: el bit n es el id n de libretro (B=0, Y=1, SELECT=2, START=3, ARRIBA=4, ABAJO=5, IZQ=6, DER=7, A=8, X=9, L=10, R=11) */
#define NB_B      0x001
#define NB_Y      0x002
#define NB_SEL    0x004
#define NB_START  0x008
#define NB_UP     0x010
#define NB_DOWN   0x020
#define NB_LEFT   0x040
#define NB_RIGHT  0x080
#define NB_A      0x100
#define NB_X      0x200
#define NB_L      0x400
#define NB_R      0x800

#define SEGA_DEV_3B_WAYPLAY   RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 3)   /* MDPAD_3B_WAYPLAY (nucleo Genesis Plus GX) */
#define SEGA_DEV_6B_WAYPLAY   RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 4)
#define SEGA_DEV_3B_TEAM      RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 5)
#define SEGA_DEV_6B_TEAM      RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 6)

/* Botones de la interfaz (menus) */
#define UI_UP     0x01
#define UI_DOWN   0x02
#define UI_LEFT   0x04
#define UI_RIGHT  0x08
#define UI_OK     0x10
#define UI_CANCEL 0x20
#define UI_START  0x40
#define UI_SQUARE 0x80             /* v0.3.5: cuadrado (borrar captura) */
#define UI_TRI    0x100            /* v0.3.5: triangulo (copiar a USB) */
#define UI_R1     0x200            /* v0.3.7: R1 (marcar captura) */

/* ------------------------------------------------------------------ */
/* Estado global                                                       */
/* ------------------------------------------------------------------ */
typedef struct {
    char     rom[420];        /* v1.7: ruta de la ROM elegida en el selector (ya no sale de config.txt) */
    char     mode[16];        /* "", "host", "client", "local" */
    char     code[32];
    char     public_ip[32];
    int      delay;           /* 0 = automatico */
    int      port;
    int      res;             /* 0 = la de la TV, 720 = forzar 720p */
    int      render;          /* 0 = GPU (escalado), 1 = CPU directo (sin transferencia GPU) */
    int      zoom;            /* 0 = automatico */
    int      audio;           /* 1 = con sonido (por defecto), 0 = sin sonido */
    int      upnp;            /* v1.6: 1 = el host abre el puerto por UPnP (por defecto), 0 = no */
} Config;

static Config   g_cfg;
static char     g_dir[256] = "/dev_hdd0/game/MEGA00001/USRDIR";
static FILE    *g_log;
static int      g_running = 1;
static const char *g_err = "";

static uint8_t *g_rom;                    /* NULL = ninguna ROM elegida (stand-by) */
static size_t   g_romsz;
static uint32_t g_romcrc;
static char     g_rom_name[ROM_NAMELEN];  /* v1.7: nombre del archivo de la ROM elegida */
static const char *g_rom_why = "";        /* por que no se pudo cargar la ROM (si hay motivo especial) */
static int      g_menu_sel;               /* v1.7: opcion marcada del menu principal */

static uint32_t g_fb[SCR_W * SCR_H];      /* lienzo ARGB */
static int      g_vid_fresh;              /* v0.3.5: 1 = el nucleo entrego una imagen nueva en este cuadro */
static int      g_shot_req;               /* v0.3.5: 1 = hay una captura pedida (L2); se toma justo despues de emular el cuadro */
static uint16_t g_pad[5];                 /* entrada SNES que ve el nucleo (puerto 0 + hasta 4 del multitap) */
static int      g_one;                    /* v0.2: 1 = partida ONLINE 1 vs 1 (1 mando por consola, 2 mandos normales) */
static int      g_proto = PROTO_VER4;     /* protocolo del saludo: PROTO_VER4 (2 vs 2) o PROTO_VER2 (1 vs 1) */
enum { ADP_AUTO = 0, ADP_WAY = 1, ADP_TEAM = 2 };
static int      g_adapter = 1;            /* 2 vs 2: 0 = sin adaptador (J-Cart), 1 = EA 4-Way Play, 2 = Sega Team Player (lo elige el host) */
static const char *const adapter_names[3] = { "J-CART / SIN ADAPTADOR", "4-WAY PLAY (EA)", "TEAM PLAYER (SEGA)" };
static int      g_four;                   /* 1 = partida 2 vs 2 (multitap en el puerto 2), 0 = SOLO con 2 mandos normales */
static unsigned g_pixfmt = RETRO_PIXEL_FORMAT_RGB565;
static uint32_t g_frame_crc;
/* v0.2.2: la suma de control de cada imagen solo sirve para detectar desincronia ONLINE; en SOLO se omite (costaba ~2,9 ms/cuadro) */
static int g_hash_on = 1;
static int g_hash_now = 1;              /* v0.3.3: online la huella se calcula solo 1 de cada 4 cuadros (en los otros vale 0 en las dos PS3) */
static int      g_core_loaded;

static int      g_net = -1;               /* socket de la partida */
static uint8_t  g_rx[512];
static int      g_rxlen;

/* ------------------------------------------------------------------ */
/* Utilidades                                                          */
/* ------------------------------------------------------------------ */
static uint32_t now_ms(void)
{
#ifdef NESNET_PS3
    u64 s, n;
    sysGetCurrentTime(&s, &n);
    return (uint32_t)(s * 1000ULL + n / 1000000ULL);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
#endif
}

/* v0.2.1: reloj en microsegundos (mismo reloj que now_ms) para el medidor de rendimiento */
static unsigned long long now_us(void)
{
#ifdef NESNET_PS3
    u64 s, n;
    sysGetCurrentTime(&s, &n);
    return (unsigned long long)s * 1000000ULL + (unsigned long long)(n / 1000ULL);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000ULL + (unsigned long long)(ts.tv_nsec / 1000);
#endif
}

static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

static void logf_(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_log) { fprintf(g_log, "[%u] %s\n", (unsigned)now_ms(), buf); fflush(g_log); }
#ifdef NESNET_HOST
    fprintf(stderr, "%s\n", buf);
#endif
}

/* ------------------------------------------------------------------ */
/* v0.2.1: medidor de rendimiento. Cada ~2 s escribe en silversky.log una linea "rend:" con el tiempo medio por   */
/* cuadro (en ms) de cada parte. Un cuadro de 60 fps dura 16,67 ms: si "trabajo" pasa de eso, la consola no llega. */
/*   nucleo = emulacion pura (CPU/PPU/audio del SNES)   video = convertir la imagen del nucleo a 32 bits            */
/*   hash   = suma de control de la imagen (solo sirve para detectar desincronia online)                           */
/*   dibujo = copiar/escalar a la pantalla (sin contar la espera del vsync)   audio = remuestreo y envio al anillo  */
/*   red    = tiempo esperando al otro jugador (solo online)   espera = tiempo libre esperando el vsync           */
/*   max    = el cuadro mas pesado de la ventana   lentos = cuadros con trabajo > 16,7 ms (de los medidos)         */
/* ------------------------------------------------------------------ */
static unsigned long long pf_run_cur, pf_vcb_cur, pf_hash_cur, pf_draw_cur, pf_wait_cur, pf_pump_cur, pf_net_cur;
static unsigned long long pf_run_s, pf_vcb_s, pf_hash_s, pf_draw_s, pf_wait_s, pf_pump_s, pf_net_s, pf_work_s, pf_max, pf_t0;
static unsigned pf_n, pf_slow, pf_skip;

/* ------------------------------------------------------------------ */
/* v0.2.5: salto de dibujo cuando va atrasado (SOLO y online).                                                      */
/* Si el cuadro actual (emulacion + lo que ya se llevaba) mas el dibujo estimado haria pasar el atraso acumulado de  */
/* SK_TOL, este cuadro NO se dibuja ni se manda a pantalla (la imagen anterior se queda un cuadro mas); el juego, el */
/* audio, los mandos y la red siguen exactamente igual. Nunca se saltan mas de SK_MAX_RUN cuadros seguidos. Solo     */
/* depende de tiempos: no toca el estado de la emulacion ni los mensajes de red.                                    */
/* ------------------------------------------------------------------ */
#define SK_FRAME_US  16667ULL      /* un cuadro a 60 Hz */
#define SK_TOL_US    3000ULL       /* atraso tolerado antes de empezar a saltar dibujos */
#define SK_LAG_MAX   20000ULL      /* tope del atraso acumulado (si la emulacion sola no llega, no crece sin fin) */
#define SK_MAX_RUN   2             /* como maximo 2 cuadros seguidos sin dibujar */
/* sk_lag = atraso acumulado respecto a un cuadro cada 16,67 ms (negativo = adelantado, hasta -SK_TOL_US) */
static long long sk_lag;
static unsigned long long sk_draw_est = 4000;
static unsigned sk_run;
static int sk_on = 1;              /* 0 = nunca saltar (solo pruebas de PC: NESNET_NOSKIP) */

static void sk_reset(void) { sk_lag = 0; sk_run = 0; }

/* partial = tiempo de trabajo de este cuadro hasta ahora (emulacion, hash, audio), sin esperas de red ni de vsync */
static int sk_should_skip(unsigned long long partial)
{
    if (!sk_on || sk_run >= SK_MAX_RUN) return 0;
    return sk_lag + (long long)partial + (long long)sk_draw_est > (long long)(SK_FRAME_US + SK_TOL_US);
}

/* work = trabajo total del cuadro (sin esperas); drew = tiempo medido del dibujo (0 si se salto) */
static void sk_account(unsigned long long work, unsigned long long drew, int skipped)
{
    long long lag = sk_lag + (long long)work - (long long)SK_FRAME_US;
    if (lag < -(long long)SK_TOL_US) lag = -(long long)SK_TOL_US;
    if (lag > (long long)SK_LAG_MAX) lag = (long long)SK_LAG_MAX;
    sk_lag = lag;
    if (skipped) { sk_run++; pf_skip++; }
    else { sk_run = 0; sk_draw_est = (sk_draw_est * 3 + drew) / 4; }
}

static void pf_cur_reset(void)
{
    pf_run_cur = pf_vcb_cur = pf_hash_cur = pf_draw_cur = pf_wait_cur = pf_pump_cur = pf_net_cur = 0;
}

static void pf_window_reset(void)
{
    pf_run_s = pf_vcb_s = pf_hash_s = pf_draw_s = pf_wait_s = pf_pump_s = pf_net_s = pf_work_s = pf_max = 0;
    pf_n = pf_slow = pf_skip = 0;
    pf_t0 = now_us();
    pf_cur_reset();
}

#define PF_MS(x)  (unsigned)((x) / 1000ULL), (unsigned)(((x) % 1000ULL) / 10ULL)

/* tf0 = now_us() al empezar el cuadro (antes de pump()); se llama justo despues de present() */
static void pf_frame_end(unsigned long long tf0)
{
    unsigned long long tf1 = now_us(), tot = tf1 - tf0, idle = pf_wait_cur + pf_net_cur, work, core, draw;
    work = tot > idle ? tot - idle : 0;
    core = pf_run_cur > pf_vcb_cur + pf_hash_cur ? pf_run_cur - pf_vcb_cur - pf_hash_cur : 0;
    draw = pf_draw_cur > pf_wait_cur ? pf_draw_cur - pf_wait_cur : 0;
    (void)core;
    pf_run_s += pf_run_cur; pf_vcb_s += pf_vcb_cur; pf_hash_s += pf_hash_cur;
    pf_draw_s += draw; pf_wait_s += pf_wait_cur; pf_pump_s += pf_pump_cur; pf_net_s += pf_net_cur;
    pf_work_s += work;
    if (work > pf_max) pf_max = work;
    if (work > 16700ULL) pf_slow++;
    pf_n++;
    pf_cur_reset();
    if (!pf_t0) pf_t0 = tf0;
    if (tf1 - pf_t0 >= 2000000ULL && pf_n > 0) {
        unsigned long long n = pf_n, el = tf1 - pf_t0;
        unsigned long long a_run = pf_run_s / n, a_vcb = pf_vcb_s / n, a_hash = pf_hash_s / n;
        unsigned long long a_core = a_run > a_vcb + a_hash ? a_run - a_vcb - a_hash : 0;
        unsigned long long a_draw = pf_draw_s / n, a_pump = pf_pump_s / n, a_wait = pf_wait_s / n, a_net = pf_net_s / n;
        unsigned long long a_work = pf_work_s / n;
        logf_("rend: fps=%u trabajo=%u.%02u [nucleo=%u.%02u video=%u.%02u hash=%u.%02u dibujo=%u.%02u audio=%u.%02u] red=%u.%02u espera=%u.%02u max=%u.%02u lentos=%u/%u saltos=%u",
              (unsigned)((n * 1000000ULL + el / 2) / el),
              PF_MS(a_work), PF_MS(a_core), PF_MS(a_vcb), PF_MS(a_hash), PF_MS(a_draw), PF_MS(a_pump),
              PF_MS(a_net), PF_MS(a_wait), PF_MS(pf_max), pf_slow, (unsigned)n, pf_skip);
        pf_window_reset();
    }
}

static uint32_t crc32_buf(const uint8_t *d, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    size_t i;
    int k;
    for (i = 0; i < n; i++) {
        c ^= d[i];
        for (k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static uint32_t fnv_u32(uint32_t h, uint32_t v)
{
    int i;
    for (i = 0; i < 4; i++) { h ^= (v >> (i * 8)) & 0xFF; h *= 16777619u; }
    return h;
}

static void pump(void);   /* atiende al sistema (boton PS, etc.) */

/* Latido: cada ~2 s escribe en silversky.log en que fase esta el programa. Si la consola se
 * cuelga, la ultima linea del log dice cuando y en que fase paso. */
static const char *g_stage = "inicio";
static uint32_t    g_hb;
static void heartbeat(void)
{
    if (++g_hb % 120 == 0) logf_("latido %u fase=%s", (unsigned)g_hb, g_stage);
}

/* ------------------------------------------------------------------ */
/* Configuracion (config.txt: clave=valor)                             */
/* ------------------------------------------------------------------ */
static void cfg_defaults(void)
{
    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.port = DEFAULT_PORT;
    g_cfg.res = 720;                      /* v1.3: por defecto 720p (probado en la PS3) */
    g_cfg.audio = 1;                      /* v1.5: sonido activado por defecto (audio=off o R2 al abrir lo apaga) */
    g_cfg.render = 1;                     /* v1.3: por defecto dibujo por CPU, sin la GPU (la ruta GPU se colgo 3 veces) */
    g_cfg.upnp = 1;                       /* v1.6: abrir el puerto por UPnP (upnp=off en config.txt lo apaga) */
}

static void cfg_load(void)
{
    char path[300], line[300];
    FILE *f;
    cfg_defaults();
    snprintf(path, sizeof path, "%s/config.txt", g_dir);
    f = fopen(path, "r");
    if (!f) { logf_("sin config.txt (%s), uso valores por defecto", path); return; }
    while (fgets(line, sizeof line, f)) {
        char *k = line, *v, *e;
        while (*k == ' ' || *k == '\t') k++;
        if (*k == '#' || *k == ';' || *k == '\n' || *k == '\r' || !*k) continue;
        v = strchr(k, '=');
        if (!v) continue;
        *v++ = 0;
        e = k + strlen(k);
        while (e > k && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        while (*v == ' ' || *v == '\t') v++;
        e = v + strlen(v);
        while (e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        if (!strcmp(k, "rom")) { /* v1.7: la ROM ya no se lee de aqui, se elige en el menu (carpeta roms) */ }
        else if (!strcmp(k, "mode"))      snprintf(g_cfg.mode, sizeof g_cfg.mode, "%s", v);
        else if (!strcmp(k, "code"))      snprintf(g_cfg.code, sizeof g_cfg.code, "%s", v);
        else if (!strcmp(k, "public_ip")) snprintf(g_cfg.public_ip, sizeof g_cfg.public_ip, "%s", v);
        else if (!strcmp(k, "delay"))     g_cfg.delay = atoi(v);
        else if (!strcmp(k, "port"))      g_cfg.port = atoi(v);
        else if (!strcmp(k, "res"))       { if (!strcmp(v, "auto")) g_cfg.res = 0; else if (!strcmp(v, "720")) g_cfg.res = 720; }
        else if (!strcmp(k, "render"))    { if (!strcmp(v, "gpu")) g_cfg.render = 0; else if (!strcmp(v, "cpu")) g_cfg.render = 1; }
        else if (!strcmp(k, "zoom"))      g_cfg.zoom = atoi(v);
        else if (!strcmp(k, "audio"))     { if (!strcmp(v, "off")) g_cfg.audio = 0; else if (!strcmp(v, "on")) g_cfg.audio = 1; }
        else if (!strcmp(k, "upnp"))      { if (!strcmp(v, "off")) g_cfg.upnp = 0; else if (!strcmp(v, "on")) g_cfg.upnp = 1; }
    }
    fclose(f);
    if (g_cfg.port <= 0 || g_cfg.port > 65535) g_cfg.port = DEFAULT_PORT;
}

/* ------------------------------------------------------------------ */
/* Fuente 5x7 (ASCII 32..90) y dibujo de texto en el lienzo            */
/* ------------------------------------------------------------------ */
static const uint8_t font5x7[59][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7F,0x14,0x7F,0x14},{0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},{0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},
    {0x21,0x41,0x45,0x4B,0x31},{0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},
    {0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},{0x36,0x49,0x49,0x49,0x36},
    {0x06,0x49,0x49,0x29,0x1E},
    {0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},{0x08,0x14,0x22,0x41,0x00},
    {0x14,0x14,0x14,0x14,0x14},{0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E},
    {0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31},{0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43}
};

static void ui_text(int x, int y, const char *s, int sc, uint32_t col)
{
    for (; *s; s++, x += 6 * sc) {
        int c = (unsigned char)*s, cx, cy, i, j;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c == '_') c = '-';                /* v1.7: la fuente no trae _ ni [ ]: nombres de ROM mas legibles */
        else if (c == '[') c = '(';
        else if (c == ']') c = ')';
        if (c < 32 || c > 90) c = '?';
        for (cx = 0; cx < 5; cx++) {
            uint8_t colbits = font5x7[c - 32][cx];
            for (cy = 0; cy < 7; cy++) {
                if (!(colbits & (1 << cy))) continue;
                for (j = 0; j < sc; j++)
                    for (i = 0; i < sc; i++) {
                        int px = x + cx * sc + i, py = y + cy * sc + j;
                        if (px >= 0 && px < SCR_W && py >= 0 && py < SCR_H)
                            g_fb[py * SCR_W + px] = col;
                    }
            }
        }
    }
}

static void ui_center(int y, const char *s, int sc, uint32_t col)
{
    int w = (int)strlen(s) * 6 * sc - sc;
    ui_text((SCR_W - w) / 2, y, s, sc, col);
}

static void ui_clear(void)
{
    int i;
    for (i = 0; i < SCR_W * SCR_H; i++) g_fb[i] = 0xFF101838;
}

/* ------------------------------------------------------------------ */
/* v0.3.0: capa de menus a 1280x720 (solo dibujo; no toca la red ni el juego)                                       */
/* Los menus se dibujan en g_hr (1280x720, ARGB) con fuentes ya rasterizadas (Orbitron y Montserrat, embebidas en     */
/* base64) y un fondo de cielo/aurora. present() muestra g_hr en lugar del lienzo 256x240 cuando g_hr_on = 1.        */
/* Solo con render=cpu y pantalla de 640x360 o mas (hr_usable); si no, los menus se dibujan como en la v0.2.9.        */
/* ------------------------------------------------------------------ */

#define HR_W 1280
#define HR_H 720
static uint32_t g_hr[HR_W * HR_H];        /* lo que se esta dibujando */
static uint32_t g_hr_sky[HR_W * HR_H];    /* fondo (cielo, aurora, estrellas, montanas), se arma una sola vez */
static uint32_t g_hr_alt[HR_W * HR_H];    /* fondo del menu en partida: juego atenuado sobre el cielo */
static int      g_hr_on;                  /* 1 = el proximo present() muestra g_hr */
static int      g_hr_ready, g_hr_fail;

#define HC_SIL   0xFFCDD6EEu
#define HC_CY    0xFF5AE1FFu
#define HC_DIM   0xFF96A5D7u
#define HC_LINE  0xFF7887C8u
#define HC_CARD  0xFF0A0E2Cu
#define HC_SEL   0xFF0E3446u
#define HC_WHITE 0xFFFFFFFFu
#define HC_TXT   0xFFE1E8FAu
#define HC_WARN  0xFFFFC040u
#define HC_BX    0xFF286EDCu
#define HC_BO    0xFFD23246u
#define HC_LOCK  0xFF505068u
#define HC_LOCKS 0xFFA0A0B0u
#define HC_EMPTY 0xFF1E285Au

enum { HF_LOGO, HF_H1, HF_CODE, HF_OB15, HF_OB17, HF_OB19, HF_OM13, HF_OM14, HF_OM16, HF_OM18, HF_BTN,
       HF_MS13, HF_MS14, HF_MS15, HF_MS17, HF_MS17B, HF_MS18, HF_COUNT };

typedef struct { uint16_t cp; uint8_t adv; int8_t xo, yo; uint8_t w, h; uint32_t off; } HrGlyph;
typedef struct { int mid, asc, n; HrGlyph *g; const uint8_t *bm; size_t bmlen; } HrFace;
static HrFace  g_hf[HF_COUNT];
static uint8_t *g_hf_blob;

/* ---- datos embebidos (generados con Pillow a partir de Orbitron y Montserrat; 4 bits de transparencia por pixel) ---- */
static const char *const hr_faces_b64[] = {
"EQwmDQAIIgAAUwApANwpJAAAAABJAAsA3Ask4gIAAEwAJwDcJySoAwAAVgAyANwyJGYGAABFACYA3CYk6gkAAFIAKQDcKSSWDAAASwAoANwoJHgPAABZACgA3CokSBIAACAAEAAAEAA8FQAATQA0ANw0JDwVAABO",
"ACoA3Cok5BgAAEEALgDcLiTYGwAARwAqANwqJBQfAAAAAAAo3///////////////2CAAAAAAAH///////////////////4AAAAAAj////////////////////5AAAABP/////////////////////1AAAA3/////",
"/////////////////gAAAv//////////////////////8wAAX///////////////////////cAAH///////////////////////4AAB/////QAAAAAAAAAAAAE////+AAAf////0AAAAAAAAAAAABP////gAAH//",
"//9AAAAAAAAAAAAAT////4AAB/////QAAAAAAAAAAAAAAAAAAAAAf////0AAAAAAAAAAAAAAAAAAAAAH////9AAAAAAAAAAAAAAAAAAAAAB////////////////////ZIAAAAAX/////////////////////gAAA",
"AC//////////////////////oAAAAN//////////////////////YAAABf/////////////////////+AAAACf/////////////////////0AAAAB/////////////////////9wAAAAAp3/////////////////",
"//gAAAAAAAAAAAAAAAAAAAAAT////4AAAAAAAAAAAAAAAAAAAAAE////+AAAAAAAAAAAAAAAAAAAAABP////gAAH////9AAAAAAAAAAAAAT////4AAB/////QAAAAAAAAAAAAE////+AAAf////0AAAAAAAAAAAA",
"BP////gAAH///////////////////////4AABf//////////////////////9wAAL///////////////////////QAAAz//////////////////////gAAAE//////////////////////YAAAAI////////////",
"////////+gAAAAAH///////////////////4AAAAAAACnf///////////////ZIAAAAAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL///",
"/6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC//",
"//+gAv////oAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAA",
"AAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAA",
"AAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAA",
"L////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL///",
"/5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL///////////////////////0AL///////////////////////0AL///////",
"////////////////0AL///////////////////////0AL///////////////////////0AL///////////////////////0AL///////////////////////0AL///////////////////////0A7/////EAAAAA",
"AAAAAAAAAAAAAF/////5AG/////5AAAAAAAAAAAAAAAAAADv////8QAM/////zAAAAAAAAAAAAAAAAAH/////3AAA//////AAAAAAAAAAAAAAAAAH/////0AAACv////9QAAAAAAAAAAAAAAAK/////0AAAAH///",
"//4AAAAAAAAAAAAAAAP/////sAAAAAf/////gAAAAAAAAAAAAAAM/////yAAAAAA7/////EAAAAAAAAAAAAAb/////gAAAAAAF/////6AAAAAAAAAAAAAO/////hAAAAAAAL/////zAAAAAAAAAAAAj/////YAAA",
"AAAAAv/////AAAAAAAAAAAAv/////AAAAAAAAACf////9gAAAAAAAAAAv/////MAAAAAAAAAHv////4AAAAAAAAABP////+gAAAAAAAAAAb/////gAAAAAAAAA3/////EAAAAAAAAAAA3/////IAAAAAAABv////",
"+AAAAAAAAAAAAE/////7AAAAAAAB7////+AAAAAAAAAAAAAL/////0AAAAAACf////9QAAAAAAAAAAAAAv/////QAAAAAC/////8AAAAAAAAAAAAAACP////9gAAAAC/////8wAAAAAAAAAAAAAADv////4QAAAF",
"/////5AAAAAAAAAAAAAAAAb/////kAAADf////8QAAAAAAAAAAAAAAAAz/////IAAH/////3AAAAAAAAAAAAAAAAAD/////7AAH/////0AAAAAAAAAAAAAAAAAAK/////0AK/////0AAAAAAAAAAAAAAAAAAAf//",
"///QP/////sAAAAAAAAAAAAAAAAAAAB/////98/////yAAAAAAAAAAAAAAAAAAAADf//////////gAAAAAAAAAAAAAAAAAAAAAX//////////gAAAAAAAAAAAAAAAAAAAAAAv/////////YAAAAAAAAAAAAAAAAA",
"AAAAAC/////////AAAAAAAAAAAAAAAAAAAAAAAAJ////////MAAAAAAAAAAAAAAAAAAAAAAAAe//////+gAAAAAAAAAAAAAAAAAAAAAAAABv//////EAAAAAAAAAAAAAAAAAAAAAAAAADf////9wAAAAAAAAAAAA",
"AAAAAAAAAAAAAAT////+AAAAAAAAAAAAAAAAAAAAAAAAAAAAv///9QAAAAAAAAAAAAAAH/////////////////////8gAB//////////////////////IAAf/////////////////////yAAH///////////////",
"//////8gAB//////////////////////IAAf/////////////////////yAAH/////////////////////8gAB//////////////////////IAAf////wAAAAAAAAAAAAAAAAAAAH////8AAAAAAAAAAAAAAAAAA",
"AB/////AAAAAAAAAAAAAAAAAAAAf////wAAAAAAAAAAAAAAAAAAAH////8AAAAAAAAAAAAAAAAAAAB/////AAAAAAAAAAAAAAAAAAAAf//////////////////MAAAAAH//////////////////zAAAAAB//////",
"////////////8wAAAAAf//////////////////MAAAAAH//////////////////zAAAAAB//////////////////8wAAAAAf//////////////////MAAAAAH//////////////////zAAAAAB/////AAAAAAAAA",
"AAAAAAAAAAAf////wAAAAAAAAAAAAAAAAAAAH////8AAAAAAAAAAAAAAAAAAAB/////AAAAAAAAAAAAAAAAAAAAf////wAAAAAAAAAAAAAAAAAAAH////8AAAAAAAAAAAAAAAAAAAB//////////////////////",
"IAAf/////////////////////yAAH/////////////////////8gAB//////////////////////IAAf/////////////////////yAAH/////////////////////8gAB//////////////////////IAAf////",
"/////////////////yAAT///////////////////6jAAAAAE/////////////////////6AAAABP/////////////////////8AAAAT//////////////////////4AAAE///////////////////////xAABP//",
"////////////////////9wAAT///////////////////////oAAE///////////////////////7AABP////gAAAAAAAAAAAAB/////AAAT////4AAAAAAAAAAAAAf////wAAE////+AAAAAAAAAAAAAH////8AA",
"BP////gAAAAAAAAAAAAB/////AAAT////4AAAAAAAAAAAAAf////wAAE////+AAAAAAAAAAAAAH////8AABP////gAAAAAAAAAAAAB/////AAAT////4AAAAAAAAAAAAAf////wAAE//////////////////////",
"/7AABP//////////////////////+gAAT///////////////////////cAAE///////////////////////xAABP//////////////////////kAAAT//////////////////////AAAAE//////////////////",
"///6AAAABP///////////////////qQAAAAAT////4AAAAAAC//////2AAAAAAAE////+AAAAAAAHf/////0AAAAAABP////gAAAAAAAL//////iAAAAAAT////4AAAAAAAAT//////QAAAAAE////+AAAAAAAAA",
"f/////+wAAAABP////gAAAAAAAAAn/////+QAAAAT////4AAAAAAAAAAz/////9gAAAE////+AAAAAAAAAAB7/////9AAABP////gAAAAAAAAAAD//////4gAAT////4AAAAAAAAAAAF//////sAAE////+AAAAA",
"AAAAAAAH/////8AABP////gAAAAAAAAAAAAK/////AAAL////6AAAAAAAAAAAB3////5AAAv////oAAAAAAAAAAAv/////kAAC////+gAAAAAAAAAAn/////+AAAL////6AAAAAAAAAAf//////RAAAv////oAAA",
"AAAAAAT//////iAAAC////+gAAAAAAAAL//////0AAAAL////6AAAAAAAAHf/////2AAAAAv////oAAAAAAADP/////5AAAAAC////+gAAAAAACv/////7AAAAAAL////6AAAAAAB//////9AAAAAAAv////oAAA",
"AABf/////+IAAAAAAC////+gAAAAA///////MAAAAAAAL////6AAAAAe//////UAAAAAAAAv////oAAAAN//////gAAAAAAAAC////////////////oAAAAAAAAAL///////////////wAAAAAAAAAAv////////",
"//////4QAAAAAAAAAC//////////////8wAAAAAAAAAAL//////////////zAAAAAAAAAAAv//////////////4QAAAAAAAAAC///////////////8AAAAAAAAAAL///////////////+gAAAAAAAAAv////oAAA",
"AN//////gAAAAAAAAC////+gAAAAHv/////1AAAAAAAAL////6AAAAAD//////8wAAAAAAAv////oAAAAABf/////+EAAAAAAC////+gAAAAAAj//////QAAAAAAL////6AAAAAAAK//////sAAAAAAv////oAAA",
"AAAADP/////4AAAAAC////+gAAAAAAAB7/////9gAAAAL////6AAAAAAAAAv//////QAAAAv////oAAAAAAAAAT//////iAAAC////+gAAAAAAAAAH//////0QAAL////6AAAAAAAAAACf/////4AAAv////oAAA",
"AAAAAAAAv/////kAAC////+gAAAAAAAAAAAd////+QAM/////3AAAAAAAAAAAAAAv/////oB7/////QAAAAAAAAAAAAI/////9AAX/////4gAAAAAAAAAABf/////yAACf/////QAAAAAAAAAAL/////9gAAAN//",
"///6AAAAAAAAAA3/////oAAAAC//////cAAAAAAAAK/////9AAAAAAb/////9AAAAAAAB//////zAAAAAACv/////iAAAAAAT/////9wAAAAAAAe/////9AAAAAC7/////sAAAAAAAAD//////oAAAAN/////+EA",
"AAAAAAAAf/////9wAACv/////zAAAAAAAAAAC//////0AAf/////9wAAAAAAAAAAAe/////+EE//////sAAAAAAAAAAAAE//////wu/////+EAAAAAAAAAAAAAf////////////0AAAAAAAAAAAAAAC/////////",
"//+AAAAAAAAAAAAAAAAe//////////wAAAAAAAAAAAAAAAAE/////////+IAAAAAAAAAAAAAAAAAj////////1AAAAAAAAAAAAAAAAAADP//////+QAAAAAAAAAAAAAAAAAAAe//////0AAAAAAAAAAAAAAAAAAA",
"AE//////IAAAAAAAAAAAAAAAAAAAAAn////2AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAA",
"AAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAA",
"AAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAD//////////+9QAAAAAAAAAu7/////////////////////77AAAAAAAAAH/v//////////",
"///////////+4gAAAAAAAAz+//////////////////////72AAAAAAAAPu///////////////////////vsAAAAAAACP7///////////////////////7jAAAAAAAN/v///////////////////////vgAAAAAAE",
"/v///////////////////////+/AAAAAAAn+/////////////////////////vQAAAAAHv7/////////////////7//////+6QAAAABf7//////+//////////7+//////79AAAAAK/v/////+/////////+/Y/v",
"/////+9QAAAC7u/////+/N/v//////79C/7/////76AAAAb+/////+7i3+///////v4D/v/////v4QAAC/7/////72Dv7//////+/hCP7/////71AAAu7/////78Ae/v//////7+EAzu/////vsAAI/v////7uIB",
"7+///////v4QBP7/////7iAAz+/////vcAHv7//////+/hAAr+/////vcAPu/////vwAAe/v//////7+EAAd7v///+/ACf7////+4wAB7+///////v4QAAX+/////uMN/v///++QAAHv7//////+/hAAAL/v///+",
"9z/v///+7RAAAe/v//////7+EAAALu7///78v+////71AAAB7+///////v4QAAAH/v//////////76AAAAHv7//////+/hAAAADP7/////////7uIAAAAe/v//////7+EAAAAC7u/////////vYAAAAB7+//////",
"/v4QAAAACP7////////vwAAAAAHv7//////+/hAAAAAAz+///////u4gAAAAAe/v//////7+EAAAAAA+7//////+9wAAAAAB7+///////v4QAAAAAAn+/////+/AAAAAAAHv7//////+/hAAAAAAAd7v////70AA",
"AAAAAe/v//////7+EAAAAAAAX+7u7u74AAAAAAAB7+///////v4QAAAAAAAK/////9EAAAAAAAHv7//////+/hAAAAAAAAKru7u7QAAAAAAAAe/v//////7+EAAAAAAAAAAAAAAAAAAAAAAB7+///////v4QAAAA",
"AAAAAAAAAAAAAAAAAAHv7//////+/hAAAAAAAAAAAAAAAAAAAAAAAe/v//////////////73AAAAAAAAAe/v//////////////7uIAAAAAAAAe/v///////////////vwAAAAAAAAe/v///////////////+9wAA",
"AAAAAe/v///////////////+7iAAAAAAAe/v////////////////78AAAAAAAe/v/////////////////vcAAAAAAe/v/////////////////u4gAAAAAe/v/////////////////+/AAAAAAe/v////////////",
"//////73AAAAAe/v//////////////////7uIAAAAe/v////////7//////////vwAAAAe/v///////////////////+9wAAAe/v///////+7u/////////+7iAAAe/v//////79f+//////////78AAAe/v////",
"//7+Cv7//////////vcAAe/v//////7+Ae7v/////////u4gAe/v//////7+EG/v/////////+/AAe/v//////7+EAv+//////////73Ae/v//////7+EALu7/////////7uIO/v//////7+EABv7//////////v",
"sN/v//////7+EAAL/v/////////++N/v//////7+EAAC7u//////////7+////////7+EAAAb+///////////v////////7+EAAAC/7///////////////////7+EAAAAu7v//////////////////7+EAAAAG/v",
"//////////////////7+EAAAAAv+//////////////////7+EAAAAALu7/////////////////7+EAAAAABv7/////////////////7+EAAAAAAL/v////////////////7+EAAAAAAC7u////////////////7+",
"EAAAAAAAb+////////////////7+EAAAAAAAC/7///////////////7+EAAAAAAAAu7v//////////////7+EAAAAAAAAG/v//////////8AAAAAAAAALu////////71AAAAAAAAAAAAAAAAAACP7////////vsA",
"AAAAAAAAAAAAAAAAAd7v////////7jAAAAAAAAAAAAAAAAAF/v/////////vkAAAAAAAAAAAAAAAAAvu/////////+7hAAAAAAAAAAAAAAAAPu///////////vcAAAAAAAAAAAAAAACf7//////////+/QAAAAAA",
"AAAAAAAAAe7v/+7u7u7u7//vQAAAAAAAAAAAAAAH/v///////////++wAAAAAAAAAAAAAA3+//5TMzMzNN/v/uIAAAAAAAAAAAAAT+/++wAAAAAAj+/++AAAAAAAAAAAAAC/7/72AAAAAAA+7/7tEAAAAAAAAAAA",
"Au7//uIAAAAAAAz+/+9QAAAAAAAAAAAI/v/vsAAAAAAACP7/7rAAAAAAAAAAAB3u/+9gAAAAAAAD7v/+4wAAAAAAAAAAX+//7iAAAAAAAADP7/75AAAAAAAAAAC+7/77AAAAAAAAAH/v/u4QAAAAAAAAA+7//vcB",
"ARERERERTu//73AAAAAAAAAJ/v///u7u7u7u7u7e///v0AAAAAAAAB7u//////////////////70AAAAAAAAf+////7u7u7u7u7u7////vsAAAAAAADf7///////////////////7iAAAAAABP7/////////////",
"///+///vgAAAAAAL/v//7u7u7u7u7u7u7v///+7RAAAAAC7v////////////////7f7//vUAAAAAj+//78zu7u7u7u7u7t7J/v/+6wAAAAHe7//vYBARERERERERAQPu///uMAAABf7//+4gAAAAAAAAAAAAAM/v",
"/++QAAAL7v/++wAAAAAAAAAAAAAAj+//7uEAAD7v//72AAAAAAAAAAAAAAA+7//+9wAAn+///uIAAAAAAAAAAAAAAAz+//79AAHu7//vsAAAAAAAAAAAAAAACP7//+9AB/7//+9gAAAAAAAAAAAAAAAD7v//7qAM",
"/v//7iAAAAAAAAAAAAAAAADP7//+4k/v//77AAAAAAAAAAAAAAAAAI/v//74vu///vYAAAAAAAAAAAAAAAAAPu///v4AAASc7////////////////slAAAAAAa/////////////////////6EAAAPf7u////////",
"/////////+7v0wAB3+/////////////////////+/RAK/v//////////////////////76BP7////+7u7u7u7u7u7u7u/////vSv7////v//////////////7////vrP7////+7u7u7u7u7u7u7u/////vz////+",
"5xERERERERERERERfu/////////vcAAAAAAAAAAAAAAAB/7///////7uEAAAAAAAAAAAAAAAAe7v//////79AAAAAAAAAAAAAAAAAN7u7u7///7+EAAAAAAAAAAAAAAAAe////////7+EAAAAAAAAAAAAAAAAM3d",
"3d3///7+EAAAAAAAABARERERERERERH///7+EAAAAAAADe7u7u7u7t3d3d3///7+EAAAAAAAHv////////////////7+EAAAAAAAHe7u7u7u7u7u7u7///7+EAAAAAAAHv7///////////////7+EAAAAAAAHv7/",
"//////////////7+EAAAAAAAHe7u7u7u7v////////7+EAAAAAAAHv////////////////7+EAAAAAAADe7u7u7u7u////////7+EAAAAAAAABAREREREe/v//////79AAAAAAAAAAAAAAAAAN/v//////7uEAAA",
"AAAAAAAAAAAAAe7v///////vcAAAAAAAAAAAAAAAB/7////////+5xERERERERERERERfu/////P7////+7u7u7u7u7u7u7u/////vyv7////v//////////////7////vpP7////+7u7u7u7u7u7u7u/////vQK",
"/v//////////////////////76AB3+/////////////////////+/RAAPf7u/////////////////+7v0wAAAa/////////////////////6EAAAAASc7////////////////slAAAAIGjYA1T8AAEEAHADnHBkA",
"AAAAQgAcAOccGV4BAABDABwA5xwZvAIAAEQAHADnHBkaBAAARQAaAOcaGXgFAABGABkA5xkZvQYAAEcAHADnHBn2BwAASAAdAOcdGVQJAABJAAcA5wgZvwoAAEoAGwDnGxkjCwAASwAbAOcbGXUMAABMABoA5xsZ",
"xw0AAE0AIADnIBkZDwAATgAcAOccGakQAABPABwA5xwZBxIAAFAAGwDnGxllEwAAUQAeAOceGbcUAABSABwA5xwZLhYAAFMAHADnHBmMFwAAVAAaAOcaGeoYAABVABwA5xwZLxoAAFYAIgDnIhmNGwAAVwAoAOco",
"GTYdAABYABwA5xwZKh8AAFkAGwDnHRmIIAAAWgAcAOccGfMhAAAwABwA5xwZUSMAADEADQDnDhmvJAAAMgAcAOccGV4lAAAzABwA5xwZvCYAADQAGQDnGRkaKAAANQAcAOccGVMpAAA2ABwA5xwZsSoAADcAFgDn",
"FhkPLAAAOAAcAOccGSItAAA5ABwA5xwZgC4AACAACwAACwDeLwAALwASAOcSGd4vAAAtABIA8xINvzAAAC4ACAD7CAU0MQAAOgAIAOwIFEgxAAAsAAgA+wgKmDEAACEABwDnCBnAMQAAPwAXAOcXGSQyAAAoAAoA",
"5woZRDMAACkACgDnChnBMwAAJQAhAOchGT40AAArAA8A7w8R2zUAAMEAHADfHCFbNgAAyQAaAN8aISk4AADNAAcA3wkh1jkAANMAHADfHCFrOgAA2gAcAN8cITk8AADRABwA3xwhBz4AAAAAS///////////2AAA",
"AAj/////////////0QAAT//////////////7AADP//////////////8gAP///////////////2AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAA",
"AAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///////////////9wAP///////////////3AA////////////////cAD///////////////9wAP///////////////3AA///zAAAAAAAADv//cAD/",
"//MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP////////////2BAAAA////////////",
"//0gAAD//////////////8AAAP//////////////9AAA///////////////3AAD///QAAAAAAADP//gAAP//9AAAAAAAAM//+AAA///0AAAAAAAAz//4AAD///QAAAAAAADP//gAAP//9AAAAAAAAM//+AAA////",
"///////////3AAD///////////////YAAP///////////////QAA////////////////QAD///////////////9wAP//9AAAAAAAAA3//3AA///0AAAAAAAADf//cAD///QAAAAAAAAN//9wAP//9AAAAAAAAA3/",
"/3AA///0AAAAAAAADf//cAD///////////////9gAP///////////////zAA///////////////7AAD//////////////9EAAP/////////////YAAAAAFz/////////////UAAJ//////////////9QAF//////",
"/////////1AA3///////////////UAD///////////////9QAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAA",
"Af//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAA",
"AAAAAAAAAP///////////////1AA3///////////////UABf//////////////9QAAn//////////////1AAAFz/////////////UAD/////////////2AAAAP//////////////0QAA///////////////7AAD/",
"//////////////8gAP///////////////2AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAA",
"Dv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA////",
"////////////YAD///////////////8gAP//////////////+wAA///////////////RAAD/////////////2AAAAP//////////////kAD//////////////5AA//////////////+QAP//////////////kAD/",
"/////////////5AA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD////////////zAAAA////////////8wAAAP////////////MAAAD/////",
"///////zAAAA////////////8wAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA//////////////+QAP//////////////kAD/////////",
"/////5AA//////////////+QAP//////////////kAD//////////////5AP//////////////kA//////////////+QD//////////////5AP//////////////kA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAP",
"//9QAAAAAAAAAAAA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAP////////////MAAA////////////8wAAD////////////zAAAP////////////MAAA////////////8wAAD///UAAAAAAAAAAAAP//9QAAAAAA",
"AAAAAA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAP//9QAAAAAAAAAAAA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAP//9QAAAAAAAAAAAA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAAAFz//////////9gAAAAJ",
"/////////////9EAAF//////////////+wAA3///////////////IAD///////////////9QAf//8gAAAAAAAA///2AB///yAAAAAAAAD///YAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAA",
"AAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAT//////2AB///yAAAABP//////YAH///IAAAAE//////9gAf//8gAAAAT//////2AB///yAAAABP//////YAH///IAAAAAAAAP//9gAf//8gAAAAAAAA///2AB///y",
"AAAAAAAAD///YAH///IAAAAAAAAP//9gAP///////////////1AA3///////////////IABf//////////////sAAAn/////////////0QAAAFz//////////9gAAAH///MAAAAAAAAF///gAB///zAAAAAAAABf",
"//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAB",
"////////////////4AAf///////////////+AAH////////////////gAB////////////////4AAf///////////////+AAH///MAAAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MA",
"AAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAAH///MB///zAf//8wH///MB///zAf//",
"8wH///MB///zAf//8wH///MB///zAf//8wH///MB///zAf//8wH///MB///zAf//8wH///MB///zAf//8wH///MB///zAf//8wH///MAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAA",
"AAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAA",
"AAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QDf//YAAAAAAAAL//+QDf//YAAAAAAAAL//+QDf//YAAAAAAAAL//+QDf//////////////+A",
"Cv//////////////9QA///////////////0AAH/////////////+IAAAO+//////////6RAAAAH///MAAAAAAAX///kAH///MAAAAAAC////gAH///MAAAAAAd///+IAH///MAAAAAC////zAAH///MAAAAAj///",
"9gAAH///MAAAAF////kAAAH///MAAAAv///7AAAAH///MAAAHf///RAAAAH///MAAAv///8gAAAAH///MAAI////QAAAAAH//////////3AAAAAAH/////////+gAAAAAAH/////////8QAAAAAAH/////////+g",
"AAAAAAH//////////3AAAAAAH///MAAJ////QAAAAAH///MAAAv///8gAAAAH///MAAAHv///RAAAAH///MAAAA////7AAAAH///MAAAAF////kAAAH///MAAAAAj///9gAAH///MAAAAAC////zAAH///MAAAAA",
"Ad///+IAH///MAAAAAAC////gAH///MAAAAAAAX///kAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAA",
"AAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8w",
"AAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf///////////////2Af///////////////2Af///////////////2Af///////////////2Af//",
"/////////////2AB///7AAAAAAAAAAj///YAAf///5AAAAAAAABf///2AAH////3AAAAAAAD////9gAB/////0AAAAAAHv////YAAf/////yAAAAAM/////2AAH//////RAAAAr/////9gAB///////AAACP////",
"//YAAf//////+gAF///////2AAH///z///9wP////P//9gAB///zz///9u///+Hv//YAAf//8h3///////8w7//2AAH///IC///////1AO//9gAB///yAE//////gADv//YAAf//8gAG////+gAA7//2AAH///IA",
"AJ///8AAAO//9gAB///yAAAL//4QAADv//YAAf//8gAAAN/zAAAA7//2AAH///IAAAAeUAAAAO//9gAB///yAAAAAQAAAADv//YAAf//8gAAAAAAAAAA7//2AAH///IAAAAAAAAAAO//9gAB///yAAAAAAAAAADv",
"//YAAf//8gAAAAAAAAAA7//2AAH///IAAAAAAAAAAO//9gAB///yAAAAAAAAAADv//YAAf//+wAAAAAAAA///2AB////kAAAAAAAD///YAH////2AAAAAAAP//9gAf////8wAAAAAA///2AB/////+EAAAAAD///",
"YAH//////QAAAAAP//9gAf//////oAAAAA///2AB///////4AAAAD///YAH///z///9QAAAP//9gAf//88////MAAA///2AB///yHv///hAAD///YAH///ID////wAAP//9gAf//8gBf///5AA///2AB///yAAj/",
"//9wD///YAH///IAAL////QP//9gAf//8gAADf///i///2AB///yAAAC7///3///YAH///IAAABP//////9gAf//8gAAAAb//////2AB///yAAAAAJ//////YAH///IAAAAAC/////9gAf//8gAAAAAB3////2AB",
"///yAAAAAAAv////YAH///IAAAAAAAT///9gAf//8gAAAAAAAH///2AAAFz//////////9YAAAAK/////////////7AAAG//////////////+QAA7///////////////AAH///////////////9AAv//8QAAAAAA",
"AA///0AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//",
"8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9AAf///////////////0AA7///////////////AABv////////////",
"//kAAAr/////////////wAAAAGz//////////9cAAAH/////////////1wAAH//////////////8AAH///////////////kAH///////////////8QH///////////////9QH///IAAAAAAAAP//9gH///IAAAAA",
"AAAP//9gH///IAAAAAAAAP//9gH///IAAAAAAAAP//9gH///IAAAAAAAAP//9gH///IAAAAAAAAP//9gH///IAAAAAAAAP//9gH///////////////9AH///////////////8QH///////////////kAH///////",
"///////7AAH/////////////xwAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IA",
"AAAAAAAAAAAAAABc///////////WAAAAAAr/////////////sAAAAG//////////////+AAAAO///////////////wAAAf///////////////zAAAv//8QAAAAAAAA///0AAAv//8QAAAAAAAA///1AAAv//8QAA",
"AAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAA",
"AAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAf/////////////////xAO/////////////////xAG/////////////////xAAr/////",
"///////////xAABs///////////////xAv/////////////XAAAC//////////////+wAAL///////////////gAAv///////////////wAC////////////////QAL///IAAAAAAAAP//9QAv//8gAAAAAAAA//",
"/1AC///yAAAAAAAAD///UAL///IAAAAAAAAP//9QAv//8gAAAAAAAA///1AC///yAAAAAAAAD///UAL///IAAAAAAAAP//9QAv///////////////0AC////////////////AAL///////////////gAAv//////",
"////////sAAC/////////////9cAAAL///IAAABv///3AAAAAv//8gAAAAn///9QAAAC///yAAAAAL////MAAAL///IAAAAADf///hAAAv//8gAAAAAC7///0AAC///yAAAAAAA////7AAL///IAAAAAAAX///9Q",
"Av//8gAAAAAAAI///1AAAH3//////////8YAAAAM/////////////7AAAI//////////////+QAA////////////////AAP///////////////8gBP//8AAAAAAAAC///zAE///wAAAAAAAAL///MAT///AAAAAA",
"AAAAAAAABP//8AAAAAAAAAAAAAAE///wAAAAAAAAAAAAAAP/////////////xgAAAP//////////////sAAAj//////////////4AAAM//////////////4AAAB9/////////////yAAAAAAAAAAAAAAL///MAAA",
"AAAAAAAAAAAv//8wAAAAAAAAAAAAAC///zAE///wAAAAAAAAL///MAT///AAAAAAAAAv//8wA////////////////yAB///////////////+AACv//////////////gAABz/////////////sAAAAH3/////////",
"/8YAAF////////////////Jf///////////////yX///////////////8l////////////////Jf///////////////yAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAA",
"AAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAA",
"AAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//",
"8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP",
"//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EA",
"AAAAAAAP//9AAf///////////////0AA7///////////////AABv//////////////kAAAr/////////////wAAAAGz//////////9cAAAj///kAAAAAAAAAAAAH///6AO///yAAAAAAAAAAAB7///EAb///sAAA",
"AAAAAAAAn///gAAN///0AAAAAAAAAAL///4AAAT///0AAAAAAAAAC///9gAAAL///2AAAAAAAABP///AAAAAL///4QAAAAAAAN///0AAAAAI///4AAAAAAAG///6AAAAAAHv//8gAAAAAA7///IAAAAAAG///6AA",
"AAAAj///gAAAAAAADf//8wAAAAL///4AAAAAAAAE///8AAAACv//9gAAAAAAAAC///9gAAA////QAAAAAAAAAC///+AAAM///0AAAAAAAAAACf//+AAF///7AAAAAAAAAAAB////EA7///IAAAAAAAAAAAB///+g",
"f///kAAAAAAAAAAAAA3///T///4QAAAAAAAAAAAABf//////9gAAAAAAAAAAAAAAv//////QAAAAAAAAAAAAAAA//////0AAAAAAAAAAAAAAAAn////7AAAAAAAAAAAAAAAAAf////IAAAAAAAAAAAAAAAAAf///",
"kAAAAAAAAAAAAAAAAAAO//8QAAAAAAAACv//8AAAAAAL//+AAAAAAC///3AE///1AAAAAB///+AAAAAAf///EADv//sAAAAAb///8wAAAADf//sAAJ///xAAAADP///5AAAAA///9gAAP///YAAAAv////4AAAAJ",
"///wAAAN///AAAAH/////1AAAA7//6AAAAf///IAAA3/////oAAAT///QAAAAv//9wAAP//////xAACv//4AAAAAz//9AACf//////YAAP//+QAAAABv//8wAO//++///AAF///zAAAAAB///5AE///1j///IAv/",
"/+AAAAAAC///4Ar///Av//9wH///gAAAAAAF///0D///kA3//9Bv//8gAAAAAAD///pf//9AB///88///QAAAAAAAK///8///gAB///7///3AAAAAAAAT//////4AAC///////EAAAAAAAAO//////IAAG//////",
"sAAAAAAAAAn/////0AAAD/////9gAAAAAAAAA/////9wAAAK/////xAAAAAAAAAA3////xAAAAT////6AAAAAAAAAACP///7AAAAAO////UAAAAAAAAAAC////YAAAAAn///4AAAAAAAAAAADP//8AAAAAA///+Q",
"AAAAAAAAAAAH//+gAAAAAA3//0AAAAAAAAAAAAH//1AAAAAACP/+AAAAAAAH///3AAAAAAAAz///AAb///9AAAAAAAr///8AAN////MAAAAAj///+AAALv///hAAAAX///+gAAAE////wAAAP////QAAAABv///6",
"AALv///hAAAAAAn///+ADf///zAAAAAAAM////a////2AAAAAAAAHv///////4AAAAAAAAAD///////7AAAAAAAAAABf/////9EAAAAAAAAAAAj////+IAAAAAAAAAAAAO////cAAAAAAAAAAAAI/////iAAAAAA",
"AAAAAF//////0QAAAAAAAAAD///////7AAAAAAAAAB7///////+QAAAAAAAAz///9c////YAAAAAAAn///9wHf///zAAAAAAf///+gAC7///4gAAAAT////AAABP///9AAAALv///RAAAAb///+wAADf///yAAAA",
"AI////gABv///0AAAAAAC////wAH///3AAAAAAAA3///AC////QAAAAAAAAD////MF///+IAAAAAAAHv//9wAK///9AAAAAAAM///7AAAN///6AAAAAAn///4QAAA////3AAAABf///0AAAAB////0AAAC////kA",
"AAAADP///hAAHf///QAAAAAALv///AAL////IAAAAAAAX///+gj///9gAAAAAAAAn///+v///6AAAAAAAAAA3///////4QAAAAAAAAAC///////zAAAAAAAAAAAG//////gAAAAAAAAAAAAK/////AAAAAAAAAAA",
"AAAe////EAAAAAAAAAAAAABP//9QAAAAAAAAAAAAAAH///MAAAAAAAAAAAAAAB///zAAAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAAH///MAAAAAAAAAAAAAAB///zAAAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAAH/",
"//MAAAAAAAAAAAAAAB///zAAAAAAAAAAAAAAAf//8wAAAAAAAAT///////////////8wBP///////////////zAE////////////////MAT///////////////8wBP///////////////zAAAAAAAAAAAAf/////",
"IAAAAAAAAAAAn/////QAAAAAAAAAAAv////+MAAAAAAAAAABz////9EAAAAAAAAAAC3////7EAAAAAAAAAAD7////6AAAAAAAAAAAF/////4AAAAAAAAAAAH/////2AAAAAAAAAAAJ/////0AAAAAAAAAAAK////",
"/jAAAAAAAAAAAc/////SAAAAAAAAAAAt/////BAAAAAAAAAAA+////+gAAAAAAAAAABf////+AAAAAAAAAAAA/////9gAAAAAAAAAAAE////////////////MAT///////////////8wBP///////////////zAE",
"////////////////MAT///////////////8wAABM//////////+zAAAACP////////////9gAABP//////////////MAAM//////////////+gAA///////////////+AAD///IAAAAACf////8AAf//8gAAAAG/",
"/////wAB///yAAAALf//////AAH///IAAATv//////8AAf//8gAAb////////wAB///yAAj////+b///AAH///IAv////8E///8AAf//8h3////6AD///wAB///17////3AAP///AAH////////1AAA///8AAf//",
"/////jAAAD///wAB///////BAAAAP///AAH/////+gAAAAA///8AAf////+AAAAAAD///wAA////////////////AAD///////////////0AAL//////////////+QAAP//////////////yAAAG////////////",
"/1AAAAA7//////////+zAAAAAAAI///0AAAAb///9AAAA/////QAAB7////0AADP////9AAK//////QAf//////0Bf//////9C////v///RoiIiB///0AAAAAP//9AAAAAD///QAAAAA///0AAAAAP//9AAAAAD/",
"//QAAAAA///0AAAAAP//9AAAAAD///QAAAAA///0AAAAAP//9AAAAAD///QAAAAA///0AAAAAP//9AAAAAD///QAAAAA///0AABc//////////+0AAAACv////////////9wAABv//////////////MAAN//////",
"////////+gAA///////////////+AAH///IAAAAAAAA///8AAf//8gAAAAAAAD///wAAAAAAAAAAAAAAP///AAAAAAAAAAAAAAA///8AAAAAAAAAAAAAAD///wAAAAAAAAAAAAAAP///AAAAXP////////////4A",
"AAr/////////////+gAAb//////////////zAADf/////////////3AAAP////////////+0AAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH/////////",
"//////8AAf///////////////wAB////////////////AAH///////////////8AAf///////////////wAAAGz/////////+0AAAAAL////////////9wAAAI//////////////MAAA//////////////+gAAL/",
"/////////////9AAA///8AAAAAAABP//4AAD///wAAAAAAAE///gAAAAAAAAAAAAAAT//+AAAAAAAAAAAAAABP//4AAAAAAAAAAAAAAE///gAAAAA////////////9AAAAAD////////////wAAAAAP/////////",
"///zAAAAA/////////////oAAAAD/////////////QAAAAAAAAAAAAAAX//9AAAAAAAAAAAAAABf//0AAAAAAAAAAAAAAF///QAD///wAAAAAAAAX//9AAP///AAAAAAAABf//0AAv///////////////AAA7///",
"///////////5AAB///////////////IAAAv/////////////UAAAAGz//////////7MAAAAAAAAAAAA+//8QAAAAAAAAAABP///xAAAAAAAAAABP////EAAAAAAAAABf////8QAAAAAAAABv/////xAAAAAAAAB/",
"//////EAAAAAAACP//////8QAAAAAACf///////xAAAAAACv////v///EAAAAAC/////gv//8QAAAAHP////cC///xAAAAHf////YAL///EAAALf////UAAv//8QAALv////QAAC///xAADP//////////////UM",
"//////////////9Qz//////////////1DP//////////////UM//////////////9QAAAAAAAAAC///xAAAAAAAAAAAAL///EAAAAAAAAAAAAv//8QAAAAAAAAAAAC///xAAAAAAAAAAAAL///EAAAAAAAAAAAAv",
"//8QAAAB////////////////AAH///////////////8AAf///////////////wAB////////////////AAH///////////////8AAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//",
"8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH/////////////tAAAAf//////////////gAAB///////////////0AAH///////////////sAAf///////////////gAAAAAAAAAAAAAAP///AAAAAAAAAAAAAAA/",
"//8AAAAAAAAAAAAAAD///wAB///yAAAAAAAAP///AAD///IAAAAAAAA///8AAP///////////////gAAz//////////////7AABf//////////////QAAAn/////////////gAAAAFz//////////7QAAAAAXP//",
"////////QAAAAAn///////////9AAAAAX////////////0AAAADP////////////QAAAAP////////////9AAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAA",
"AAH///IAAAAAAAAAAAAAAf////////////+0AAAB//////////////+AAAH///////////////QAAf//////////////+wAB///////////////+AAH///IAAAAAAAA///8AAf//8gAAAAAAAD///wAB///yAAAA",
"AAAAP///AAH///IAAAAAAAA///8AAf//8gAAAAAAAD///wAA///////////////+AADP//////////////sAAF//////////////9AAACf////////////+AAAAAXP//////////tAAA7//////////YEADv////",
"///////RAO////////////sA7////////////yDv////////////YAAAAAAAAAAM//9gAAAAAAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAAAAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAA",
"AAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAAAAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAAAAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAAAAAAAAz//3AAAAAAAAAADP//cAAA",
"AAAAAAAM//9wAAAAAAAAAAz//3AAAFz//////////8QAAAAJ/////////////3AAAF//////////////9QAAz//////////////8AAD///////////////8AAf//8gAAAAAAAD///wAB///yAAAAAAAAP///AAH/",
"//IAAAAAAAA///8AAf//8gAAAAAAAD///wAA///yAAAAAAAAP///AAD///////////////4AAM//////////////+gAAn//////////////3AADv//////////////wAAP///////////////wAB///yAAAAAAAA",
"P///AAH///IAAAAAAAA///8AAf//8gAAAAAAAD///wAB///yAAAAAAAAP///AAH///IAAAAAAAA///8AAP///////////////gAAz//////////////7AABf//////////////QAAAn/////////////cAAAAFz/",
"/////////7QAAAAAbP//////////swAAAAr/////////////YAAAf//////////////yAADv//////////////kAAf///////////////QAC///xAAAAAAAAX//9AAL///EAAAAAAABf//4AAv//8QAAAAAAAF//",
"/gAC///xAAAAAAAAX//+AAL///EAAAAAAABf//4AAf///////////////gAA7//////////////+AAB///////////////4AAAr//////////////gAAAGz////////////+AAAAAAAAAAAAAABf//4AAAAAAAAA",
"AAAAAF///gAAAAAAAAAAAAAAX//+AAAAAAAAAAAAAABf//4AAAAAAAAAAAAAAF///QAB///////////////9AADP//////////////kAAD//////////////8gAAB/////////////9gAAAATP//////////swAA",
"AAAAAAAAAAj8AAAAAAAAAF/8AAAAAAAAAv/8AAAAAAAAHf/8AAAAAAAAv//8AAAAAAAI///5AAAAAABf///AAAAAAAL///4QAAAAAA3///MAAAAAAL///2AAAAAACP//+gAAAAAAX///wAAAAAAC///+EAAAAAAN",
"///0AAAAAAC///9wAAAAAAj///oAAAAAAE///9AAAAAAAv///iAAAAAADf//9AAAAAAAr///cAAAAAAAz//6AAAAAAAAz//QAAAAAAAAz/4gAAAAAAAAz/QAAAAAAAAAz3AAAAAAAAAAAP////////8wAP//////",
"//8wAP////////8wAP////////8wAP////////8wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAv//8AL///AC///wAv//8AL/",
"//AC///wAv//8AL///AC///wAv//8AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAC///wAv//8AL///AC///wAv//8AL///AC///wAv//8AL///AC///wAv//4AL//5AC//4QAv/iAALX",
"AAAA///yAP//8gD///IA///yAP//8gD///IA///yAP//8gD///IA///yAP//8gD///IA///yAP//8gD///IA///yAP//8gCqqqEAAAAAAAAAAAD///IA///yAP//8gD///IA///yD///////////xgAA////////",
"////+wAP////////////9wD/////////////4A//////////////IAAAAAAAAAAA///zAAAAAAAAAAAP//8wAAAAAAAAAAD///MAAAAAAAAAAA///zAAAAAAAAAAAP//8wAAAAAAAAAAD///MAAAAZ7////////y",
"AAAD7/////////4AAADf/////////3AAAF//////////sAAACf////////xgAAAAr//5AAAAAAAAAAAK//+QAAAAAAAAAACv//kAAAAAAAAAAAAAAAAAAAAAAAAAAK//+QAAAAAAAAAACv//kAAAAAAAAAAAr//5",
"AAAAAAAAAAAK//+QAAAAAAAAAACv//kAAAAAAAAAAAB9//AAC///8ACP///wAP////AC////8AP///VAA///8AAD///wAAP///AAA///8AAD///wAAP///AAA///8AAD///wAAP///AAA///8AAD///wAAP///AA",
"A///8AAD///1QAL////wAP////AAj///8AAL///wAAB9//AB//xQAAH///kAAf///2AB////0AH////wAFb///EAAv//8QAC///xAAL///EAAv//8QAC///xAAL///EAAv//8QAC///xAAL///EAAv//8QAC///x",
"AAL///EAAv//8QBW///xAf////AB////0AH///9gAf//+QAB//xQAAACrv//xQAAAAAAAACvkAAAA//////3AAAAAAABz/kAAADf//////IAAAAAAt//kAAAP///////cAAAAAPv//kAAAX//gAK//kAAAAF////",
"kAAAb//gAK//oAAABv////YAAAb//gAK//oAAAj////2AAAAX//gAK//kAAK////9AAAAAP///////cAHP///+MAAAAADf//////IC3////RAAAAAAA//////3A+////sQAAAAAAACrv//xAT////6AAAAAAAAAA",
"AAAAAG////+AAAAAAAAAAAAAAACP////YI3//9cAAAAAAAAAr////0Hf////+wAAAAAAAc////4wn//////2AAAAAAHf///9IA7//////8AAAAAD7////BAA//8wBf/+AAAABP////oAAB//8wBf/+AAAAT////4",
"AAAB//8wBf/+AAAAf///9gAAAA//8wBf/+AAAAf///UAAAAA7//////7AAAAf//jAAAAAAj//////2AAAAf/0gAAAAAADf////+wAAAAf8EAAAAAAAAI7//9cAAAAAAP//8wAAAAAP//8wAAAAAP//8wAAAAAP//",
"8wAAb////////8b////////8b////////8b////////8b////////8AAAP//8wAAAAAP//8wAAAAAP//8wAAAAAP//8wAAAAAP//8wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAP//9AAAAAAAAAAAAA",
"AE///wAAAAAAAAAAAAAAj//8AAAAAAAAAAAAAADP//gAAAAAAAAAAAAAAP//9AAAAAAAAAAAAAAE///xAAAAAAAAAAAAAAj//8AAAAAAAAAAAAAAAAAAAAAAAAAAAABL///////////YAAAACP/////////////R",
"AABP//////////////sAAM///////////////yAA////////////////YAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAA",
"AAAADv//cAD///MAAAAAAAAO//9wAP///////////////3AA////////////////cAD///////////////9wAP///////////////3AA////////////////cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA",
"///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AAAAAAAADv//cAAAAAAAAAAAAB///zAAAAAAAAAAAABf//8AAA",
"AAAAAAAAAAn//7AAAAAAAAAAAAAN//9wAAAAAAAAAAAAH///MAAAAAAAAAAAAF///wAAAAAAAAAAAAAAAAAAAAAAAAD//////////////5AA//////////////+QAP//////////////kAD//////////////5AA",
"//////////////+QAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA////////////8wAAAP////////////MAAAD////////////zAAAA////",
"////////8wAAAP////////////MAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//////////////kAD//////////////5AA////////",
"//////+QAP//////////////kAD//////////////5AAL///IAb//+AAr//6AA7//2AC///yAG///gAK//+gAAAAAAAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI//",
"/AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAAAAAAAAAA3//3AAAAAAAAAAAAAAH///QAAAAAAAAAAAAABf//8AAAAAAAAAAAAAAJ///AAAAAAAAAAA",
"AAAA3//4AAAAAAAAAAAAAAH///QAAAAAAAAAAAAABf//8AAAAAAAAAAAAAAAAAAAAAAAAAAAAFz//////////9YAAAAK/////////////7AAAG//////////////+QAA7///////////////AAH/////////////",
"//9AAv//8QAAAAAAAA///0AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EA",
"AAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9AAf///////////////0AA7///////////////",
"AABv//////////////kAAAr/////////////wAAAAGz//////////9cAAAAAAAAAAI///QAAAAAAAAAAAAAAv//5AAAAAAAAAAAAAAD///UAAAAAAAAAAAAAA///8QAAAAAAAAAAAAAH///QAAAAAAAAAAAAAAv/",
"/5AAAAAAAAAAAAAAD///UAAAAAAAAAAAAAAAAAAAAAAAAAAC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC",
"///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAA",
"AA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9AAf///////////////0AA7///////////////AABv//////////////kAAAr/",
"////////////wAAAAGz//////////9cAAAAAAAF8/qMAAAAAAAAAAAAACP///8UAOzAAAAAAAAAI////////MAAAAAAAAAj///////8wAAAAAAAAB3EBfv///zAAAAAAAAAAAAAAbP+2AAAAAAAAAAAAAAAAAAAA",
"AAAAAAAAAAAAAAAAAAAAAAAB///7AAAAAAAAD///YAH///+QAAAAAAAP//9gAf////YAAAAAAA///2AB/////zAAAAAAD///YAH/////4QAAAAAP//9gAf/////9AAAAAA///2AB//////+gAAAAD///YAH/////",
"//gAAAAP//9gAf///P///1AAAA///2AB///zz///8wAAD///YAH///Ie///+EAAP//9gAf//8gP////AAA///2AB///yAF////kAD///YAH///IACP///3AP//9gAf//8gAAv///9A///2AB///yAAAN///+L///",
"YAH///IAAALv///f//9gAf//8gAAAE///////2AB///yAAAABv//////YAH///IAAAAAn/////9gAf//8gAAAAAL/////2AB///yAAAAAAHf////YAH///IAAAAAAC////9gAf//8gAAAAAABP///2AB///yAAAA",
"AAAAf///YAwjDAA6FwAAMAAmAN8mIQAAAAAxABIA3xIhcwIAADIAJgDfJiGcAwAAMwAmAN8mIQ8GAAA0ACIA3yIhgggAADUAJgDfJiGzCgAANgAmAN8mISYNAAA3AB4A3x4hmQ8AADgAJgDfJiGIEQAAOQAmAN8m",
"IfsTAAAtABgA7xgRbhYAACAADwAADwA6FwAAAAAAS+/////////////+kwAAAAAAC/////////////////+AAAAAAL//////////////////+AAAAAf///////////////////8wAAAO////////////////////",
"sAAAP/////////////////////AAAF/////////////////////xAABv///6AAAAAAAABP//////8gAAb///+gAAAAAAAH////////IAAG////oAAAAAAAn////////yAABv///6AAAAAAHP////////8gAAb///",
"+gAAAAAt//////////IAAG////oAAAAE///////////yAABv///6AAAAb//////j7///8gAAb///+gAACf/////9EO////IAAG////oAAL//////sADv///yAABv///6AC3/////+AAA7///8gAAb///+gPv////",
"/2AAAO////IAAG////pv/////+MAAADv///yAABv///+//////0gAAAA7///8gAAb/////////+xAAAAAO////IAAG/////////5AAAAAADv///yAABv////////YAAAAAAA7///8gAAb///////9AAAAAAAAO//",
"//IAAG///////SAAAAAAAADv///yAABf////////////////////8gAAX/////////////////////EAAC/////////////////////gAAAN////////////////////kAAABf///////////////////yAAAACf",
"//////////////////YAAAAACf////////////////9gAAAAAAA67/////////////2SAAAAAAAAAADP////AAAAAAr/////AAAAAH//////AAAABf//////AAAAP///////AAAB7///////AAAM////////AACv",
"////////AAj/////////AG//////////A///////////Lv////9f////aZmZmZUf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf",
"////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAS+//////",
"///////+kwAAAAAAC/////////////////+AAAAAAM//////////////////+QAAAAf///////////////////9AAAAO////////////////////sAAAP/////////////////////AAAF//////////////////",
"///xAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///yAAAAAAAAAAAAAAAAAAAA7///8gAAAAAAAAAAAAAAAAAAAO////IAAAAAAAAAAAAAAAAAAADv///yAAAA",
"AAAAAAAAAAAAAAAA7///8gAAAABb7/////////////////EAAAAc///////////////////wAAAA3///////////////////sAAACf///////////////////zAAAA////////////////////kAAABP////////",
"//////////+AAAAAX/////////////////6jAAAAAG////oAAAAAAAAAAAAAAAAAAABv///6AAAAAAAAAAAAAAAAAAAAb///+gAAAAAAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAAAAAABv///6AAAAAAAAAAAA",
"AAAAAAAAb/////////////////////IAAG/////////////////////yAABv////////////////////8gAAb/////////////////////IAAG/////////////////////yAABv////////////////////8gAA",
"b/////////////////////IAAAAAbO/////////////HEAAAAAAALf///////////////+QAAAAAAe//////////////////MAAAAAr//////////////////9AAAAAf///////////////////1AAAAb///////",
"////////////+QAAAI////////////////////sAAACf///3AAAAAAAAAABf///7AAAAn///9wAAAAAAAAAAX///+wAAAJ////cAAAAAAAAAAF////sAAAAAAAAAAAAAAAAAAABf///7AAAAAAAAAAAAAAAAAAAA",
"X///+wAAAAAAAAAAAAAAAAAAAF////sAAAAAAAL////////////////7AAAAAAAC////////////////+QAAAAAAAv////////////////kAAAAAAAL/////////////////IAAAAAAC/////////////////5AA",
"AAAAAv/////////////////QAAAAAAL/////////////////8AAAAAAAAAAAAAAAAAAAAf////AAAAAAAAAAAAAAAAAAAAH////wAAAAAAAAAAAAAAAAAAAB////8AAAAAAAAAAAAAAAAAAAAf////AAAJ////cA",
"AAAAAAAAAAH////wAACf///3AAAAAAAAAAAB////8AAAj////////////////////+AAAH/////////////////////QAAA/////////////////////gAAADP///////////////////yAAAALv////////////",
"//////YAAAAAPf////////////////9wAAAAAABs//////////////2SAAAAAAAAAAAAAAAAAK////IAAAAAAAAAAAAAAAAL////8gAAAAAAAAAAAAAAAc/////yAAAAAAAAAAAAAAAt//////IAAAAAAAAAAAAA",
"A+//////8gAAAAAAAAAAAABP///////yAAAAAAAAAAAABf////////IAAAAAAAAAAABv////////8gAAAAAAAAAACP/////////yAAAAAAAAAACf//////////IAAAAAAAAACv//////////8gAAAAAAAAHP////",
"//fv///yAAAAAAAAHf//////UO////IAAAAAAALf/////+MA7///8gAAAAAAPv/////8EADv///yAAAAAAT//////6AAAO////IAAAAAX//////4AAAA7///8gAAAAb//////1AAAADv///yAAAAf///////////",
"////////+QC////////////////////5AL////////////////////kAv///////////////////+QC////////////////////5AL////////////////////kAv///////////////////+QAAAAAAAAAAAAAA",
"7///8gAAAAAAAAAAAAAAAADv///yAAAAAAAAAAAAAAAAAO////IAAAAAAAAAAAAAAAAA7///8gAAAAAAAAAAAAAAAADv///yAAAAAAAAAAAAAAAAAO////IAAAAAAAAAAAAAAAAA7///8gAAAAAAAAAAAAAAAADv",
"///yAAAAAG/////////////////////yAABv////////////////////8gAAb/////////////////////IAAG/////////////////////yAABv////////////////////8gAAb/////////////////////IA",
"AG/////////////////////yAABv///6AAAAAAAAAAAAAAAAAAAAb///+gAAAAAAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAAAAAABv///6AAAAAAAAAAAAAAAAAAAAb///+gAAAAAAAAAAAAAAAAAAAG////oA",
"AAAAAAAAAAAAAAAAAABv/////////////////qMAAAAAb///////////////////kAAAAG////////////////////oAAABv////////////////////UAAAb////////////////////8AAAG//////////////",
"///////wAABv////////////////////8QAAAAAAAAAAAAAAAAAAAO////IAAAAAAAAAAAAAAAAAAADv///yAAAAAAAAAAAAAAAAAAAA7///8gAAAAAAAAAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///y",
"AABv///6AAAAAAAAAAAA7///8gAAX/////////////////////EAAE/////////////////////wAAAP////////////////////wAAACf///////////////////1AAAADf//////////////////oAAAAAHP//",
"//////////////+QAAAAAABb7/////////////6jAAAAAAAAW+//////////////IAAAAAAAG////////////////yAAAAAAAM////////////////8gAAAAAAj/////////////////IAAAAAAP////////////",
"/////yAAAAAAT/////////////////8gAAAAAF//////////////////IAAAAABv///6AAAAAAAAAAAAAAAAAAAAb///+gAAAAAAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAAAAAABv///6AAAAAAAAAAAAAAAA",
"AAAAb///+gAAAAAAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAAAAAABv/////////////////qMAAAAAb///////////////////kAAAAG////////////////////oAAABv////////////////////UAAAb///",
"/////////////////8AAAG/////////////////////wAABv////////////////////8QAAb///+gAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAA",
"AAAAAO////IAAG////oAAAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAX/////////////////////EAAE/////////////////////wAAAP////////////////////wAAACP//////////////////",
"/1AAAADP//////////////////oAAAAAG/////////////////+QAAAAAABb7/////////////6jAAAA3//////////////HAAAA3///////////////4wAA3////////////////yAA3////////////////8AA",
"3/////////////////MA3/////////////////gA3/////////////////kAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oA",
"AAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oA",
"AAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oA",
"AAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAW+/////////////+pAAAAAAAG/////////////////+gAAAAAM//////",
"////////////+wAAAAj///////////////////9gAAAP////////////////////0AAAT/////////////////////EAAF/////////////////////yAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAAAAAA",
"AO////IAAG////oAAAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///yAABf////////////////////8QAAP/////////////////////AA",
"AA7///////////////////+gAAAL////////////////////cAAAH////////////////////9AAAE/////////////////////wAABf////////////////////8gAAb///+gAAAAAAAAAAAO////IAAG////oA",
"AAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAX/////////////////////EAAE//////////////",
"///////wAAAP////////////////////sAAACP///////////////////0AAAADP//////////////////kAAAAAG/////////////////+QAAAAAABb7/////////////6jAAAAAAAAbO/////////////9kgAA",
"AAAALf////////////////9wAAAAAe//////////////////9wAAAAv///////////////////8gAAAv////////////////////kAAAb////////////////////9AAAH/////////////////////wAACP///5",
"AAAAAAAAAAAA////8AAAj///+QAAAAAAAAAAAP////AAAI////kAAAAAAAAAAAD////wAACP///5AAAAAAAAAAAA////8AAAj///+QAAAAAAAAAAAP////AAAI////kAAAAAAAAAAAD////wAAB/////////////",
"////////8AAAb/////////////////////AAAB/////////////////////wAAAK////////////////////8AAAAe////////////////////AAAAAt///////////////////wAAAAAGzv////////////////",
"8AAAAAAAAAAAAAAAAAAAAP////AAAAAAAAAAAAAAAAAAAAD////wAAAAAAAAAAAAAAAAAAAA////8AAAAAAAAAAAAAAAAAAAAP////AAAAAAAAAAAAAAAAAAAAD////wAAAAAAAAAAAAAAAAAAAA////8AAAj///",
"//////////////////AAAE/////////////////////QAAAN////////////////////kAAABf///////////////////yAAAACf//////////////////cAAAAACf////////////////9wAAAAAABL7///////",
"//////6SAAAAAE////////////4AAE////////////4AAE////////////4AAE////////////4AAE////////////4AAE////////////4AAE////////////4AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABAxzACcXAAAgAAUAAAUAAAAAACEAAwD1AwsA",
"AAAAIgAGAPUGCxEAAAAjAAwA9QwLMgAAACQADAD0DA50AAAAJQAOAPUOC8gAAAAmAA4A9Q4LFQEAACcAAwD1AwtiAQAAKAAEAPUEC3MBAAApAAQA9QQLiQEAACoABwD1CAufAQAAKwAGAPkHB8sBAAAsAAMA/gME",
"5AEAAC0ACAD7CAXqAQAALgADAP4DAv4BAAAvAAgA9QgLAQIAADAADQD1DQstAgAAMQAGAPUGC3UCAAAyAAwA9QwLlgIAADMADAD1DAvYAgAANAALAPULCxoDAAA1AAwA9QwLVwMAADYADAD1DAuZAwAANwAKAPUK",
"C9sDAAA4AA0A9Q0LEgQAADkADAD1DAtaBAAAOgADAPcDCZwEAAA7AAMA9wMLqgQAADwABwD3Bwm7BAAAPQAKAPkKB9sEAAA+AAcA9wgJ/gQAAD8ACgD1CgsiBQAAQAAMAPUMC1kFAABBAA0A9Q0LmwUAAEIADAD1",
"DAvjBQAAQwAMAPUMCyUGAABEAA0A9Q0LZwYAAEUACwD1CwuvBgAARgALAPULC+wGAABHAAwA9QwLKQcAAEgADQD1DQtrBwAASQADAPUDC7MHAABKAAwA9QwLxAcAAEsADAD1DAsGCAAATAAMAPUMC0gIAABNAA4A",
"9Q4LiggAAE4ADAD1DAvXCAAATwAMAPUMCxkJAABQAAwA9QwLWwkAAFEADQD1DQudCQAAUgAMAPUMC+UJAABTAAwA9QwLJwoAAFQACwD1DAtpCgAAVQAMAPUMC6sKAABWAA8A9Q8L7QoAAFcAEgD1EgtACwAAWAAM",
"APUMC6MLAABZAAwA9Q0L5QsAAFoADAD1DAstDAAAWwAEAPUEC28MAABcAAgA9QgLhQwAAF0ABAD1BAuxDAAAXwAMAAAMAscMAABgAAMA8QQP0wwAAGEACgD3CgnxDAAAYgAKAPQKDB4NAABjAAoA9woJWg0AAGQA",
"CgD0CgyHDQAAZQAKAPcKCcMNAABmAAcA9AcM8A0AAGcACgD3CgwaDgAAaAAKAPQKDFYOAABpAAQA9AQMkg4AAGoABP30Bw+qDgAAawAKAPQKDN8OAABsAAUA9AUMGw8AAG0ADwD3Dwk5DwAAbgAKAPcKCX0PAABv",
"AAoA9woJqg8AAHAACgD3CgzXDwAAcQAKAPcKDBMQAAByAAgA9wgJTxAAAHMACgD3CglzEAAAdAAHAPQHDKAQAAB1AAoA9woJyhAAAHYADAD3DAn3EAAAdwAQAPcQCS0RAAB4AAoA9woJdREAAHkACgD3CgyiEQAA",
"egAKAPcKCd4RAAB7AAQA9QQLCxIAAHwAAwD0Aw4hEgAAfQAEAPUFCzYSAAB+AAYA+wYFUhIAAOEACwDzCw1hEgAA6QAKAPMKDakSAADtAAMA8wQN6hIAAPMACgDzCg0EEwAA+gAKAPMKDUUTAADBAA0A8Q0PhhMA",
"AMkACwDxCw/oEwAAzQADAPEEDzsUAADTAAwA8QwPWRQAANoADADxDA+zFAAA8QALAPQLDA0VAADRAAwA8gwOTxUAAPwACgD0CgyjFQAA3AAMAPIMDt8VAAC/AAoA9QoLMxYAAKEAAwD1AwtqFgAAsAAHAPUHC3sW",
"AAAmIAkA/gkCohYAABMgCwD7CwWrFgAAFCAMAPsMBccWAACsIAwA9QwL5RYAAC/S/S/S/S/S/S/R2wAC/S/QH9v0H9v0H9v0AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAADPMC/QAAL9AI9gH//////1H//////1",
"AB/QB/cAAF+QC/MAAI+TH/AAj//////gj//////gB/gA3xAADfID/AAAAAAv0AAACf////5gX//////xf3Av0Azzf3Av0AAAf3Av0AAAX/////5gCf/////xAAAv0Azzf3Av0AzzX//////xCv////5wAAAv0AAA",
"AAAv0AAABu/kAAAHkB///gAAn5BPYI8gC/9AT2CPId/jAB///z79EAAG7+n/sAAAAABv+T3/oAAI/3DP//YAr/UA7AL4Af4wAM//9gHSAAA9/6AAv////lAACP/////wAAr1AAAO8QAK9QAAAAAACf5gAAAAAB//",
"/mADhAA/wq/+Z/cAP8ACr//3AD/AAAO//3Af///////1Bu////+ilB/R/R/QAAAAAAAAAAAAAAAABuof+j/AP8A/wD/AP8A/wD/AH/oG6i+xL/kE+wT7BPsE+wT7BPsE+y/5L7EAP8AABU/CQF///+Bd//+xAv/6",
"AAv7/0ACsWgAAAAAAAAAAAAAAAAAAAAAAAC/QAAL9ADP//9s///2AL9AAAv0AAAAAAA/w/w/krEf///wH///8AAAAAAAAAAAAAAAAD/D/AAAACsAAAHcAAAL9wAAn6AABv0AAD/iAAHvQAAM9wAAr6AAAOwAAADB",
"AAAABe////+gAP//////YC/QAAHP+AL9AALf/4Av0ATvyPgC/Qb/sG+AL9j/kAb4Av//cABvgC//UAAG+AD//////2AF7////6AAAD/3Ae/3DP/3n9n3AAj3AAj3AAj3AAj3AAj3AAj3AAj3Be////+gD//////1",
"L9AAAAb4AAAAAAb4AAAAAAb4Bu/////2D/////+gL9AAAAAAL9AAAAAAL//////4L//////4Bu////5AH//////gP8AAAA7wAAAAAA7xAF/////wAF/////yAAAAAAf3AAAAAAf3P8AAAAf3H//////1Be////+Q",
"AAAAj9AAAACv/QAAAL//0AABz/j9AALv4x/QA++xAf0A7/////9e//////UAAAAf0AAAAAH9AAAAAB/QAC//////+C//////+C/QAAAAAC/QAAAAAC//////oC//////9QAAAAAG+AAAAAAG+C/QAAAG+A//////",
"9gXv////oAXv///9AA/////9AC/QAAAAAC/QAAAAAC//////oC//////9S/QAAAG+C/QAAAG+C/QAAAG+A//////9gXv////oP////1A/////+AAAAAP8AAAAA/wAAAAD/AAAAAP8AAAAA/wAAAAD/AAAAAP8AAA",
"AA/wAAAAD/AF7////6AA//////9wL9AAAAb4Av0AAABvgB/QAAAG+AD//////1Av//////gC/QAAAG+AL9AAAAb4AP//////YAXv////oAAG7////5Af//////U/wAAAB/c/wAAAB/c/wAAAB/cf//////cG7///",
"//cAAAAAB/cAAAAAB/cf//////UF7////5A/w/wAAAAAAAAAA/w/wD+z+wAAAAAAAAAD2T+z+TsQAAAIUABe9QPP+yn/1QDv0AAJ/9UAA8/8IABe9QAACFAf////sB////+wAAAAAAAf////sB////+wAAAAAAAA",
"AAAAABoQAAAf+AAACf/lAAA8/8EAAK/zADz/wQn/5QAf9wAAGhAAAI/////Cj/////oAAAAC/QAAAAL9AAAAAv0ATf//+gDv///CAP8AAAAAAAAAAAD/AAAAAP8AAAAF7////6AP//////Yv0AAABvgv0I/8Jvgv",
"0///pvgv1fIMxvgv0/////gv0I////gv0AAAAAAP//////gF7/////gF7////7EA//////+AH9AAAAX6Av0AAABfoC/QAAAF+gL//////6Av//////oC/QAAAF+gL9AAAAX6Av0AAABfoC/QAAAF+gAf/////mAf",
"//////Ef0AAADPMf0AAADPQf//////Mf//////Uf0AAABfof0AAABfsf0AAABfof//////gf/////7EF7/////kP//////kv0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAP//////kF",
"7/////kv/////7EC//////+AL9AAAAX6Av0AAABfoC/QAAAF+gL9AAAAX6Av0AAABfoC/QAAAF+gL9AAAAX6Av//////gC//////sQAv/////8L//////C/QAAAAAv0AAAAAL9AAAAAC/////0Av////9AL9AAAA",
"AC/QAAAAAv/////8L//////AL//////C//////wv0AAAAAL9AAAAAC/QAAAAAv////9AL/////QC/QAAAAAv0AAAAAL9AAAAAC/QAAAAAAXv////sA//////9y/QAAAF+i/QAAAAAC/QAAAAAC/QAAz/+i/QAAz/",
"+i/QAAAF+i/QAAAF+g//////+AXv////sS/QAAAB/gL9AAAAH+Av0AAAAf4C/QAAAB/gL9AAAAH+Av//////4C///////gL9AAAAH+Av0AAAAf4C/QAAAB/gL9AAAAH+AC/S/S/S/S/S/S/S/S/S/S/QAAAAAC/Q",
"AAAAAC/QAAAAAC/QAAAAAC/QAAAAAC/QAAAAAC/QAAAAAC/QAAAAAC/Q/wAAAC/Q3/////+wTf////wgL9AAAE/yL9AAAe9wL9AADPoAL9AAf8AAL9AD/hAAL///9gAAL////hAAL9AD/8AAL9AAP/oAL9AABP9w",
"L9AAAF/yL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL//////6L//////6L/YAAACf8C//QAAG//Av//IAT//wL9v9Eu+P8C/Q3837D/Av0B7/0A/wL9AD/hAP",
"8C/QAFMAD/Av0AAAAA/wL9AAAAAP8C/QAAAAD/Av9gAABfov/0AABfov/+IABfov2/0ABfov0N+wBfov0C74Bfov0AT/Vfov0ABv+fov0AAJ//ov0AAAv/ov0AAAHfoG7////6Af//////cvwAAABvk/wAAABvk/",
"wAAABvk/wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7Av/////7Ev//////gv0AAABfov0AAABfov0AAABfov//////gv/////7Av0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAG7////6AB//////9w",
"L8AAAAb5A/wAAABvkD/AAAAG+QP8AAAAb5A/wAAABvkD/AAAAG+QL8AAAAb5Af///////gbv/////+Av/////7Av//////cv0AAABvkv0AAABvov0AAABvkv//////cv/////7Av0ABP9QAv0AAH/yAv0AAAv9Av",
"0AAAHfgG7////6Af//////Y/wAAAB/g/wAAAAAA/wAAAAAAf/////7AG7/////cAAAAAB/k/wAAAB/kf//////cG7////7C///////G///////EAAE+wAAAAAE+wAAAAAE+wAAAAAE+wAAAAAE+wAAAAAE+wAAAA",
"AE+wAAAAAE+wAAAAAE+wAAA/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7A/8gAAAADPgJ+gAAAAX+AB/zAAAA72AAf8AAAH/AAADvUAAf8w",
"AABf4ACfoAAAAM9wL/IAAAAD/xv4AAAAAAr9/gAAAAAAH/9gAAAAAACP0AAAAE/AAAX+AAAv4A7yAAv/UACPgAn4AB//oADvMAP+AG/P8QT9AADfMM9b9gn3AACPkv8F/A/yAAAv6PkA/3/AAAAM//QAr/9gAAAH",
"/+AAT/8QAAAB/4AADvsAAAAAvyAACfUAAD/0AAAv9gj/IAHfoACv4Qz8AAAN/K/hAAAC7/8wAAAAb/kAAAAC7/8wAAAN/K/hAACv4Qz8AAj/IAHfoD/0AAAv9m/hAAAI/QCvwAAF/yAB75AC/2AAA/9g36AAAAf/",
"z+EAAAAL//QAAAAAHvgAAAAAAM8wAAAAAAzzAAAAAADPMAAAAAAM8wAAAD//////+T//////+QAAAAHP9AAAAC7+IAAABP/BAAAAb/oAAAAI/4AAAACv9gAAABz/QAAAAD//////+T//////+T/7P/s/wD/AP8A/",
"wD/AP8A/wD/7P/vRAAAA7AAAAK+QAAAM9gAAAe9AAAA/4gAABv0AAACfoAAADPcAAAHsAAAAOz/6P/oF+gX6BfoF+gX6BfoF+j/6P/o///////g///////hvkC/QDvEAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA/",
"////oD/////3AAAABfkAAAAF+T/////5P/////k/wAAF+R/////5B+////k/wAAAAD/AAAAAP8AAAAA/////sD/////3P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/////3P////7AG7///+R/////5P7AAAAA/",
"sAAAAD+wAAAAP7AAAAA/sAAAAB/////5Bu////kAAAAM8wAAAAzzAAAADPML////84/////zr1AADPOvUAAM869QAAzzr1AADPOvUAAM84/////zG/////MG7///oB/////2P7AABfk/sAAF+T/////5P/////k/",
"sAAAAB/////5Bu////kG7/8h///yP8AAA///8j///yP8AAA/wAAD/AAAP8AAA/wAAD/AAAP8AAAI////kD/////1b5AACPdvkAAI92+QAAj3b5AACPdvkAAI90/////3CP////cAAAAI9wD////1AP///5A/wAAA",
"AD/AAAAAP8AAAAA/////sD/////3P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/wD/AAAArgD/AP8A/wD/AP8A/wD/AP8AAAP8AAA/wAAAAAAAP8AAA/wAAD/AAAP8AAA/wAAD/AAAP8AAA/wAA",
"D/AAAP8N///g3//UAD/AAAAAP8AAAAA/wAAAAD/AAARTP8AAb/M/wAX/UD/AT/YAP///cAA///+QAD/AP/kAP8AD74A/wAAu9j/AA/wAP8AD/AA/wAP8AD/AA/wAP8AD/AAf/5Bu+T///////7ED////////gD/A",
"AM8wBPoD/AAM8wBPoD/AAM8wBPoD/AAM8wBPoD/AAM8wBPoD/AAM8wBPoD/AAM8wBPoAP////7A/////9z/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX6Bu///6Af////9z+wAAX5P7AABfk/sAAF",
"+T+wAAX5P7AABfkf////9wbv//+gP////7A/////9z/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/////9z////+wP8AAAAA/wAAAAD/AAAAAG/////KP////8r9AAA3yv0AADfK/QAAN8r9AAA3yv0AADfKf////",
"8hv////yAAAADfIAAAAN8gAAAA3yBu//+x////s/wAAAP8AAAD/AAAA/wAAAP8AAAD/AAAA/wAAABu///7Ef////+E+wAAAAT7AAAAAf////sAbv///3AAAABvk/////9wn///+wP8AAA/wAAD/AAAP///I///8j",
"/AAAP8AAA/wAAD/AAAP8AAAf//8gbv/yP8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfkf////9wbv//+wb9AAAA32DfUAAF/gBf0AAN9QAN9gBv0AAE/gDvQAAAz3f8AAAAP+7zAAAAC/+wAAAAAv",
"8gAAT8AAT/MADfMO8wC/+gA/0Aj5Af//EJ9wAv8I/M+A7yAAz271X+b8AABv/+AO//YAAA//gAf/8QAACv8QAf+gAAAE+gAAn1AAP/QADfkI/iC/0ACv2v4QAAz/8wAABP+gAAAd//QAAL/Y/yAI/iC/0D/0AA35",
"b5AACPdvkAAI92+QAAj3b5AACPdvkAAI92+QAAj3X5AACPc/////9wj////3AAAACPcA7///9QDv//+gP/////o/////+gAAAc/1AAA+/TAABv+xAACf+AAADP9QAAA/////+j/////6BN0O/Q/wD/B/4K9gX+AP",
"8A/wDv0E3T/D/D/D/D/D/D/D/D/D/D/D/D/D/D+wA/9wBfoAX6AE/iAM9AT9EF+gBfoD/3A/sACP1yQwS/sAAAAAAAAAAAAAAB/gAAAABfoAAAAAj2AAAAAAAAAAP////6AD/////3AAAAAF+QAAAABfkD/////5",
"A/////+QP8AABfkB/////5AH7///+QAAAL9AAAAA/wAAAAP8AAAAAAAAAAbv//+gH/////Y/sAAF+T+wAAX5P/////k/////+T+wAAAAH/////kG7///+Qv0DvEv0AAAP8A/wD/AP8A/wD/AP8A/wD/AAABfoAAA",
"AJ9gAAAAzyAAAAAAAAAG7///oB/////3P7AABfk/sAAF+T+wAAX5P7AABfk/sAAF+R/////3Bu///6AAAF+gAAAAn2AAAADPMAAAAAAAAD/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX5H/////cG",
"7///sAAABPsAAAAAAH+AAAAAAAv0AAAAAAAAAAAABe////+xAP//////gB/QAAAF+gL9AAAAX6Av0AAABfoC//////+gL//////6Av0AAABfoC/QAAAF+gL9AAAAX6Av0AAABfoAAAAM8wAAAAD/AAAAAD+wAAAA",
"AAAAAC//////wv/////8L9AAAAAC/QAAAAAv0AAAAAL/////QC/////0Av0AAAAAL9AAAAAC//////wv/////8AO8R/gX6AAAC/QL9Av0C/QL9Av0C/QL9Av0C/QL9AAAAX6AAAAAAj3AAAAAAzzAAAAAAAAAAAG",
"7////6Af//////cvwAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7AAAAX6AAAAAAj3AAAAAAzzAAAAAAAAAAA/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/",
"wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7AAT+kzEAACEp7hAAAAAAAAA/////sAP/////cD/AAAX6A/wAAF+gP8AABfoD/AAAX6A/wAAF+gP8AABfoD/AAAX6AABf6DQAAAAgKf0AAAAAAAAAAv",
"9gAABfov/0AABfov/+IABfov2/0ABfov0N+wBfov0C74Bfov0AT/Vfov0ABv+fov0AAJ//ov0AAAv/ov0AAAHfoADvb6AAAO9voAAAAAAAA/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+R/////3",
"Bu///7AAAO9voAAAAO9voAAAAAAAAAA/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7AAAADfEAAAAN8QAAAAAAAAAADfEBv///8An///5QC/",
"QAAAAL9AAAAAv0AAAACf////+hv////6P8P8AALaP8P8P8P8P8P8P8AH7+QC///gX1CfFfUJ8S///gB+/kAAAAAAAAAAAAAAAAAAAAAAAAA/x/fPM/x/fPM//////AP/////wAAAAAAAAAAAAAAAAAAAAAAAP///",
"///3P//////3AAAAAAAAAAAAAAAAAAAAAAAAAE7////zAO/////zAP4AAAAAf/////oAf/////oAAP4AAAAAf/////oAf/////oAAP4AAAAAAO/////zAE7////zBA1zAP0cAAAgAAUAAAUAAAAAACEABAD0BAwA",
"AAAAIgAGAPQGDBgAAAAjAA4A9A4MPAAAACQADQDyDRCQAAAAJQAQAPQQDPgAAAAmABAA9BAMWAEAACcABAD0BAy4AQAAKAAFAPQFDNABAAApAAUA9AUM7gEAACoACAD0CQwMAgAAKwAHAPgICEICAAAsAAQA/gQE",
"YgIAAC0ACQD6CQZqAgAALgAEAP4EAoUCAAAvAAkA9AkMiQIAADAADgD0Dgy/AgAAMQAHAPQHDBMDAAAyAA4A9A4MPQMAADMADgD0DgyRAwAANAAMAPQMDOUDAAA1AA4A9A4MLQQAADYADgD0DgyBBAAANwALAPQL",
"DNUEAAA4AA4A9A4MFwUAADkADgD0DgxrBQAAOgAEAPYECr8FAAA7AAQA9gQM0wUAADwACAD2CArrBQAAPQALAPkLBxMGAAA+AAgA9gkKOgYAAD8ADAD0DAxnBgAAQAAOAPQODK8GAABBAA4A9A4MAwcAAEIADgD0",
"DgxXBwAAQwAOAPQODKsHAABEAA4A9A4M/wcAAEUADQD0DQxTCAAARgAMAPQNDKEIAABHAA4A9A4M7wgAAEgADgD0DgxDCQAASQAEAPQEDJcJAABKAA0A9A0MrwkAAEsADgD0Dgz9CQAATAANAPQODFEKAABNABAA",
"9BAMpQoAAE4ADgD0DgwFCwAATwAOAPQODFkLAABQAA0A9A4MrQsAAFEADwD0DwwBDAAAUgAOAPQODFsMAABTAA4A9A4MrwwAAFQADQD0DQwDDQAAVQAOAPQODFENAABWABEA9BEMpQ0AAFcAFAD0FAwLDgAAWAAO",
"APQODIMOAABZAA4A9A4M1w4AAFoADgD0DgwrDwAAWwAFAPQFDH8PAABcAAkA9AkMnQ8AAF0ABQD0BQzTDwAAXwAOAAAOAvEPAABgAAQA8AQQ/w8AAGEADAD2DAofEAAAYgALAPMLDVsQAABjAAwA9gwKoxAAAGQA",
"CwDzCw3fEAAAZQAMAPYMCicRAABmAAcA8wcNYxEAAGcADAD2DA6REQAAaAALAPMLDeURAABpAAQA8wQNLRIAAGoABPzzCBFHEgAAawALAPMLDYsSAABsAAYA8wYN0xIAAG0AEQD2EQr6EgAAbgAMAPYMCk8TAABv",
"AAwA9gwKixMAAHAACwD2Cw7HEwAAcQALAPYLDhQUAAByAAkA9gkKYRQAAHMADAD2DAqOFAAAdAAHAPMHDcoUAAB1AAwA9gwK+BQAAHYADQD2Dgo0FQAAdwASAPYSCnoVAAB4AAwA9gwK1BUAAHkADAD2DA4QFgAA",
"egAMAPYMCmQWAAB7AAUA9AUMoBYAAHwABADyBBC+FgAAfQAFAPQFDN4WAAB+AAcA+QcH/BYAAOEADADyDA4VFwAA6QALAPILDmkXAADtAAQA8gQOthcAAPMADADyDA7SFwAA+gAMAPIMDiYYAADBAA4A8A4QehgA",
"AMkADQDwDRDqGAAAzQAEAPAEEFIZAADTAA4A8A4QchkAANoADgDwDhDiGQAA8QAMAPIMDlIaAADRAA4A8A4QphoAAPwADADzDA0WGwAA3AAOAPEOD2QbAAC/AAsA9AsMzRsAAKEABAD0BAwPHAAAsAAHAPQHDCcc",
"AAAmIAoA/goCURwAABMgDAD6DAZbHAAAFCAOAPoOBn8cAACsIA4A9A4MqRwAAA/zD/MP8w/zD/MP8w/zD/MO4wAAD/MP8w/4/w/4/w/4/wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAP/EA/0AAAK+QB/0A",
"D///////4A///////+AAC/gAf7AAAA/0AM9wAAA/8AD/MAB///7v//9gf///////YAP/EA/0AAAH/AA/8AAAC/cAj7AAAAAAB/wAAAAAAH/AAAAH7/////oD///////4b9AH/ACPtv0Af8AAAG/QB/wAAAP/////",
"/6AH7/////+AAAB/wAj7AAAH/ACPtv0Af8AI+0///////4B+/////6AAAAf8AAAAAAB/wAAABN/8IAAAHEAO//+wAALvQC+wD/AAX/4gL7AP8Af/0gAP///Ar/sAAATf/Dz/gAAAAAAD7/e//lAAAF/+Of//8gAH",
"/9EM8Qn1AJ/7AAzxCfUA34AACf//8gDFAAABv/5QAH7////5AAAD//////9gAAf8AAAAv4AAB/wAAAAAAAAG/mAAAAAAAAr//mAAARAAH/r//WA/8AAf8hn//Y/wAB/yABn///EAH/IAABn//3AO////////8QPf",
"/////TOxD/MP8w/zAAAAAAAAAAAAAAAAAAAAAAAAA98g7/If9AH/EB/xAf8QH/EB/xAf8QH/QA7/ID3yD9QA//ED/zAP8wD/MA/zAP8wD/MA/zA/8w//EP1AAA32AABy32RQT////QTP//6gAN//YACP+/8gAaYL",
"UAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAG/QAABv0AC////zv///8wBv0AAAb9AAAAAAAAAAAAAf8h/yH+AdMA////8A////8AAAAAAAAAAAAAAAAAAAAAAAAB/yH/IAAAADwAAAAe0AAADfoAAAv8AAAI/hAABv",
"8wAAT/UAAC73AAAd+gAAC/wAAADuEAAADSAAAAACz/////wwDP//////0A/zAAAK//EP8wABz//xD/MALv+v8Q/zBP/3L/EP82//QC/xD/v/4wAv8Q///RAAL/EP/7AAAC/xDP//////0ALP/////TAAC/8gCf/y",
"Bv//JP+/8kVB/yAAH/IAAf8gAB/yAAH/IAAf8gAB/yAAH/ID3/////0wDf//////4A/zAAAAL/EAAAAAAC/xAAAAAAAv8QLP/////+AN//////0wD/MAAAAAAA/zAAAAAAAP8wAAAAAAD///////8Q////////ED",
"3////+gADv//////UB/yAAAAv4AAAAAAAL+AAAAAAAC/gAAP/////3AAD//////QAAAAAAA/8AAAAAAAP/Af8gAAAD/wDv//////0APf/////CAAAAAJ/wAAAAC//wAAABz//wAAAt/8/wAAPv+D/wAE//UD/wBv",
"/jAD/wDv//////zv//////wAAAAD/wAAAAAD/wAAAAAD/wAP///////xD///////8Q/zAAAAAAAP8wAAAAAAD/MAAAAAAA///////TAP///////gAAAAAAAv8QAAAAAAL/EP8wAAAC/xDf//////4APf/////TAD",
"z/////IADf/////yAA/zAAAAAAAP8wAAAAAAD/MAAAAAAA///////TAP///////gD/MAAAAv8Q/zAAAAL/EP8wAAAC/xDf//////4APP/////TD/////1A//////8QAAAAD/MAAAAA/zAAAAAP8wAAAAD/MAAAAA",
"/zAAAAAP8wAAAAD/MAAAAA/zAAAAAP8wAAAAD/MDz/////0wDf//////4A/zAAAAL/EP8wAAAC/xD/MAAAAv8Q3//////+AO///////wD/MAAAAv8Q/zAAAAL/EP8wAAAC/xDf//////4APP/////TAD3/////wg",
"Dv//////wB/yAAAAP/Af8gAAAD/wH/IAAAA/8A7///////AD3//////wAAAAAAA/8AAAAAAAP/AAAAAAAD/wDv//////wAPf/////CAf8h/yAAAAAAAAAAAAAAAAH/If8i/xL/EAAAAAAAAAAAAABVAv8S/xL9As",
"IAAAAZMAAH/zAF7/0Tz/5wDv+RAA7/kQADz/9wAAXf/hAAB/8wAAAZMP/////gD/////4AAAAAAAAP/////gD/////4AAAAAAAAAAAAAAAALIAAAAP+RAAAM//cAAAXv/lAAAH//IAAH//IAXv/VAM/+cAAP+RAA",
"ALIAAAB//////UB///////AAAAAAH/IAAAAAH/IAAAAAH/IAG/////AAn////UAAv4AAAAAAAAAAAAAAAAAAAAAAv4AAAAAAv4AAAAADz/////0wDf//////0A/zAAAAL/EP8xv/sS/xD/Ov//ov8Q/z3QDeL/EP",
"890A3i/xD/Ov////8Q/zG/////EP8wAAAAAADf//////8QPP//////ECz/////1ADP//////8A/zAAAAD/MP8wAAAA/zD/MAAAAP8w/zAAAAD/MP///////zD///////8w/zAAAAD/MP8wAAAA/zD/MAAAAP8w/z",
"AAAAD/MP//////oAD///////gA/0AAAAj7AP9AAAAI/AD/QAAACPsA///////6AP///////xD/QAAAAP8w/0AAAAD/QP9AAAAA/zD///////8Q///////lADz//////yDf//////8g/zAAAAAAAP8wAAAAAAD/MA",
"AAAAAA/zAAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAAAADf//////8gPf//////IP//////1AD///////8A/zAAAAD/MP8wAAAA/zD/MAAAAP8w/zAAAAD/MP8wAAAA/zD/MAAAAP8w/zAAAAD/MP8wAA",
"AA/zD///////8A///////UAP//////8w///////zD/QAAAAAAP9AAAAAAA/0AAAAAAD/////9wAP/////3AA/0AAAAAAD/QAAAAAAP9AAAAAAA///////zD///////MP//////8w///////zD/QAAAAAAP9AAAAA",
"AA/0AAAAAAD/////9wAP/////3AA/0AAAAAAD/QAAAAAAP9AAAAAAA/0AAAAAAD/QAAAAAADz/////1ADf//////8A/zAAAAH/IP8wAAAAAAD/MAAAAAAA/zAADf//MP8wAA3//zD/MAAAAf8w/zAAAAH/MP8wAA",
"AB/yDf//////4APf/////UAP8wAAAAz3D/MAAAAM9w/zAAAADPcP8wAAAAz3D/MAAAAM9w////////cP///////3D/MAAAAM9w/zAAAADPcP8wAAAAz3D/MAAAAM9w/zAAAADPcP8w/zD/MP8w/zD/MP8w/zD/MP",
"8w/zD/MAAAAAAP9QAAAAAA/1AAAAAAD/UAAAAAAP9QAAAAAA/1AAAAAAD/UAAAAAAP9QAAAAAA/1/1AAAAD/XvUAAAAP9L///////xHP/////lAP8wAAAv+wD/MAAB3+EA/zAADP8gAP8wAK/0AAD/MAf/YAAA//",
"//+QAAAP////kAAAD/MAf/YAAA/zAAn/QAAP8wAAz/IAD/MAAB3+EA/zAAAC/7AP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAAAAD///",
"////8w////////MP/AAAAAL/wA//oAAAHv/AD//3AADP/8AP+/9QCv/PwA/zv/N/9o/AD/MM/v+Qj8AP8wHv+wCPwA/zAD/QAI/AD/MABCAAj8AP8wAAAACPwA/zAAAAAI/AD/MAAAAAj8AP/AAAAB/zD/+gAAAf",
"8w//+AAAH/MP+/9gAB/zD/Ov9AAf8w/zDP8gH/MP8wHv4R/zD/MAL/wf8w/zAAT/v/MP8wAAb//zD/MAAAj/8w/zAAAAr/MD3/////1ADf//////4B/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/y",
"H/IAAAAf8h/yAAAAH/If8gAAAB/yDf//////4APf/////UAP//////1AD///////4A/zAAAAH/IP8wAAAB/zD/MAAAAf8w/zAAAAH/IP///////gD//////9QA/zAAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAD",
"3/////0wAN///////gAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAN////////oD3///////of//////0wH///////4B/yAAAAH/If8gAAAB/yH/IA",
"AAAf8h/yAAAAH/If///////gH//////9QB/yAAb/kAAf8gAAf/cAH/IAAAn/UB/yAAAAv/EE3/////1ADv//////4C/xAAAAL/Ev8QAAAAAAL/EAAAAAAA7//////TAE3//////gAAAAAAAv8QAAAAAAL/Ev8QAA",
"AC/xD///////4ATf/////TCv//////+a///////5AAAK+QAAAAAAr5AAAAAACvkAAAAAAK+QAAAAAAr5AAAAAACvkAAAAAAK+QAAAAAAr5AAAAAACvkAAAAAAK+QAAAf8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAA",
"AB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yDf//////4APf/////UAv9wAAAAAC/3CP8QAAAAC/0ADvoAAAAF/0AAX/QAAADfsAAAz9AAAH/yAAAC/2AAH/gAAAAJ/xAK/gAAAA",
"Ae+QP/UAAAAABv89+wAAAAAADP7/IAAAAAAAP/+QAAAAAAAAr+EAAAA/8gAAT/QAAC/yDfgAAK/6AACP0Af+AAH//wAA73AB/0AG//9gBP8QAL+gDPmvwAr7AABf8C/zT/If9QAAD/aP0A74b+AAAAr873AI/s+Q",
"AAAE//8QAv//MAAAAO/7AADP/QAAAACP9QAAb/cAAAAAL/AAAB/xAAAv+gAAAM/gBv+AAAv/MACf9QCP9QAAC/82/4AAAADf7/oAAAAAHv/AAAAAAB7/wAAAAADf7/oAAAAL/zb/gAAAn/UAj/UABv+AAAv/MC/6",
"AAAA3+Bf9QAAAD/3Cf8gAAHvsADf0QAM/hAAL/sAn/MAAAX/hv9wAAAAn//7AAAAAAz/4QAAAAAC/0AAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAv///////xL///////8QAAAAAL/+AAAAAB3/wQAAAA",
"Pv+gAAAABf/3AAAAAI//UAAAAAr/4wAAAAHP/BAAAAAe/6AAAAAAL///////8S////////Ef/zH/8x/yAf8gH/IB/yAf8gH/IB/yAf8gH/8x//PSAAAADtEAAAC/wAAAAd+gAAAC/3AAAAT/UAAABv8wAAAJ/hAA",
"AAv8AAAADfoAAAAu0AAAADwv/yL/8gH/IB/yAf8gH/IB/yAf8gH/IB/yL/8i//If///////wH///////8F/gH/MM9wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAH/////sQH/////+gAAAAAF/gAAAAAF/gH///",
"///gH//////gH/EAAF/gH/EAAF/gDv/////gA9/////gH/IAAAAB/yAAAAAf8gAAAAH/////sR//////sf8gAAT+H/IAAE/x/yAABP8f8gAAT/H/IAAE/x/yAABP4f/////7H/////sQA9/////QDv/////QL/EA",
"AAAAL/EAAAAAL/EAAAAAL/EAAAAAL/EAAAAAL/EAAAAADv/////gA9/////gAAAAAN9gAAAADfYAAAAA32Cf////9m//////afoAAA32n6AAAN9p+gAADfafoAAA32n6AAAN9p+gAADfZv/////2Cf////9gA9//",
"//sQDv////+gL/EAAF/QL/EAAF/gL//////gL//////gL/EAAAAAL/EAAAAADv/////gA9/////gA9//8O///x/yAAH///8f///x/yAAH/IAAf8gAB/yAAH/IAAf8gAB/yAAH/IAAAXv///6AB//////cE/gAACP",
"oE/gAACPsE/gAACPsE/gAACPsE/gAACPsE/gAACPsB//////sAXv////sAAAAACPsAAAAACPoACv////cACv///6AB/yAAAAAf8gAAAAH/IAAAAB/////7Ef/////7H/IAAE/h/yAABP8f8gAAT/H/IAAE/x/yAA",
"BP8f8gAAT/H/IAAE/x/yAABP8B/xH/EAAB3RH/Ef8R/xH/Ef8R/xH/Ef8R/xAAAN9gAADfYAAAAAAAAEUgAADfYAAA32AAAN9gAADfYAAA32AAAN9gAADfYAAA32AAAN9gAADfYAAA32L///9C///oAf8gAAAAH/",
"IAAAAB/yAAAAAf8gAAvaH/IADP8x/yAL/0Af8gr/UAH///9gAB////QAAf8gr/MAH/IAz+IB/yAB39Ef8gAB77Af8gAf8gAf8gAf8gAf8gAf8gAf8gAf8gAf8gAf8gAf8gAO//MD3/Mf///////+cAH/////////",
"QB/yAA71AAv3Af8gAO9QAL9wH/IADvUAC/cB/yAA71AAv3Af8gAO9QAL9wH/IADvUAC/cB/yAA71AAv3Af8gAO9QAL9wH/////sQH/////+wH/IAAE/gH/IAAE/wH/IAAE/wH/IAAE/wH/IAAE/wH/IAAE/wH/IA",
"AE/wH/IAAE/wA9////sQDv////+gL/EAAF/QL/EAAF/gL/EAAF/gL/EAAF/gL/EAAF/gL/EAAF/QDv////+gA9////sQH/////sR//////sf8gAAT+H/IAAE/x/yAABP8f8gAAT/H/IAAE/x/yAABP4f/////7H/",
"////sR/yAAAAAf8gAAAAH/IAAAAB/yAAAAAJ/////2b/////9q+QAADfavkAAA32r5AAAN9q+QAADfavkAAA32r5AAAN9m//////YJ/////2AAAAAN9gAAAADfYAAAAA32AAAAAN9gPf//+w7///+x/xAAAB/xAA",
"AB/xAAAB/xAAAB/xAAAB/xAAAB/xAAAB/xAAAATf///6AA7/////gC/wAABvwC/wAAAAAA/////7EATf////kAAAAABv0C/wAABv0A7/////kAPf///7EB/yAAH/IAAf8gAB////H///8f8gAB/yAAH/IAAf8gAB",
"/yAAH/IAAO///wPf//Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+AO/////6AD3///+xBf8wAAAJ/hDfsAAAL/cAT/QAAK/QAAv8AAP/UAAD/1AL/AAAAK/QT/QAAAAv9s",
"+wAAAACf//IAAAAAH/+gAAAAAAf/EAAAP/IABf9gAB/0DfgADP/QAH/gB/4AP//1AN+AAf9Qr+38A/8gAK/B/4b/OfwAAE/6/xDvvvYAAA7/+gCP//EAAAj/9AAf/6AAAAH/0AAK/0AAAAC/YAAD/gAAL/oAAN/g",
"Bv9wC/8wAJ/1n/UAAAv//3AAAAHf+gAAAALv/AAAAA3//5AAAK/0j/YAB/9gC/8wL/kAAN/gT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wH/////+wBe////+wAAAAAI+w",
"AAAAAI+wAK////+AAK////oAH//////wH//////wAAAALf/AAAAE7/sAAAB//4AAAAr/9QAAAc/9IAAADv+xAAAAH//////wH//////wAb9gv/YO9xDvUC/1CfwQn+IA71AO9QDvcQv/YCz2H/If8h/yH/If8h/y",
"H/If8h/yH/If8h/yH/If8h/yH/Iv0wL/4AT/EB/yAf9QCv0Az9Af8wH/IE/xL/4C/TB/1gAZ///ZICjuYAAAAAAAAAAAAAAAAAAAAAAH/AAAAAAL+AAAAAAP9AAAAAAAAAAAH/////sQH/////+gAAAAAF/gAAAA",
"AF/gH//////gH//////gH/EAAF/gH/EAAF/gDv/////gA9/////gAAAv8QAAAAf9AAAAAL+QAAAAAAAAAAPf///7EO/////6L/EAAF/S/xAABf4v/////+L//////i/xAAAAAv8QAAAADv/////gPf////4I+wz3",
"D/MAAB/xH/Ef8R/xH/Ef8R/xH/Ef8R/xAAAL+AAAAAAP9AAAAAA/8AAAAAAAAAAAA9////sQDv////+gL/EAAF/QL/EAAF/gL/EAAF/gL/EAAF/gL/EAAF/gL/EAAF/QDv////+gA9////sQAAAL+AAAAAAP9AAA",
"AAA/8AAAAAAAAAAAH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gDv////+gA9////sQAAAAj8AAAAAAAM9wAAAAAAD/MAAAAAAAAAAAAALP/////UAM///////wD/MAAAAP",
"8w/zAAAAD/MP8wAAAA/zD/MAAAAP8w////////MP///////zD/MAAAAP8w/zAAAAD/MP8wAAAA/zD/MAAAAP8wAAAf8gAAAAAF/gAAAAAAn6AAAAAAAAAAAAD///////MP//////8w/0AAAAAAD/QAAAAAAP9AAA",
"AAAA//////cAD/////9wAP9AAAAAAA/0AAAAAAD/QAAAAAAP//////8w///////zC/gP9E/wAAAP8w/zD/MP8w/zD/MP8w/zD/MP8w/zD/MAAACfsAAAAAAA32AAAAAAAf8gAAAAAAAAAAAAA9/////9QA3/////",
"/+Af8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8g3//////+AD3/////1AAAAAn7AAAAAAAN9gAAAAAAH/IAAAAAAAAAAAAB/yAAAAH/If8gAAAB/yH/IAAAAf",
"8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/IN///////gA9/////9QAAM+zAAAAAP//7jAAADBK/SAAAAAAAAAB/////7EB//////sB/yAABP4B/yAABP8B/yAABP8B/y",
"AABP8B/yAABP8B/yAABP8B/yAABP8B/yAABP8AAAz7QAAAAAAO//7kAAAAAwOv0gAAAAAAAAAAAP/AAAAB/zD/+gAAAf8w//+AAAH/MP+/9gAB/zD/Ov9AAf8w/zDP8gH/MP8wHv4R/zD/MAL/wf8w/zAAT/v/MP",
"8wAAb//zD/MAAAj/8w/zAAAAr/MAB/yPsAAAB/yPsAAAAAAAAAAf8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+AO/////6AD3///+xAAAF/m/QAAAABf5v0AAAAAAAAAAAAf",
"8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yDf//////4APf/////UAAAAAP8wAAAAD/MAAAAAAAAAAAAP8wAAAAD/IAr////gCP///9",
"MAr4AAAAAK+AAAAACvgAAAAAj//////wr/////8f8h/yAAAe4R/yH/If8h/yH/If8h/yH/IE3/sQ///6P6AP4/oA/h///7BN/7EAAAAAAAAAAAAAAAAAAAAAAAAAAAAf8v8/9B/y/z/0H//////xH//////xAAAA",
"AAAAAAAAAAAAAAAAAAAAAAAAAAAAH///////8B////////AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABv/////sACv/////7AAz3AAAAAAb//////wAG//////8AAAz3AAAAAAAM9wAAAAAG//////8ABv",
"//////AAAM9wAAAAAACv/////7AAG/////+wBQ9zAGElAAAgAAYAAAYAAAAAACEABADyBA4AAAAAIgAHAPIHDhwAAAAjAA8A8g8OTQAAACQADwDwDxK2AAAAJQASAPISDj0BAAAmABIA8hIOuwEAACcABADyBA45",
"AgAAKAAFAPIFDlUCAAApAAUA8gUOeAIAACoACQDyCg6bAgAAKwAIAPcJCeECAAAsAAQA/gQFCgMAAC0ACgD5CgcUAwAALgAEAP4EAjcDAAAvAAoA8goOOwMAADAAEADyEA6BAwAAMQAHAPIHDvEDAAAyABAA8hAO",
"IgQAADMAEADyEA6SBAAANAAOAPIODgIFAAA1ABAA8hAOZAUAADYAEADyEA7UBQAANwANAPINDkQGAAA4ABAA8hAOnwYAADkAEADyEA4PBwAAOgAEAPUEC38HAAA7AAQA9QQOlQcAADwACQD1CQuxBwAAPQAMAPcM",
"CeMHAAA+AAkA9QoLGQgAAD8ADQDyDQ5QCAAAQAAQAPIQDqsIAABBABAA8hAOGwkAAEIAEADyEA6LCQAAQwAQAPIQDvsJAABEABAA8hAOawoAAEUADwDyDw7bCgAARgAOAPIODkQLAABHABAA8hAOpgsAAEgAEADy",
"EA4WDAAASQAEAPIEDoYMAABKAA8A8g8OogwAAEsADwDyDw4LDQAATAAPAPIPDnQNAABNABIA8hIO3Q0AAE4AEADyEA5bDgAATwAQAPIQDssOAABQAA8A8g8OOw8AAFEAEQDyEQ6kDwAAUgAQAPIQDhsQAABTABAA",
"8hAOixAAAFQADgDyDw77EAAAVQAQAPIQDmQRAABWABMA8hMO1BEAAFcAFgDyFg5ZEgAAWAAPAPIPDvMSAABZAA8A8hAOXBMAAFoAEADyEA7MEwAAWwAFAPIFDjwUAABcAAoA8goOXxQAAF0ABQDyBQ6lFAAAXwAQ",
"AAAQAsgUAABgAAQA7gUS2BQAAGEADQD1DQsFFQAAYgANAPEND00VAABjAA0A9Q0LrxUAAGQADQDxDQ/3FQAAZQANAPUNC1kWAABmAAgA8QgPoRYAAGcADQD1DRDdFgAAaAANAPEND0UXAABpAAQA8QQPpxcAAGoA",
"BfzxCRPFFwAAawAMAPENDxsYAABsAAcA8QcPfRgAAG0AEwD1EwuyGAAAbgANAPUNCxsZAABvAA0A9Q0LYxkAAHAADQD1DQ+rGQAAcQANAPUNDw0aAAByAAoA9QoLbxoAAHMADQD1DQumGgAAdAAIAPEID+4aAAB1",
"AA0A9Q0LKhsAAHYADwD1DwtyGwAAdwAUAPUUC8UbAAB4AA0A9Q0LMxwAAHkADQD1DRB7HAAAegANAPUNC+McAAB7AAUA8gUOKx0AAHwABADwBBJOHQAAfQAFAPIGDnIdAAB+AAgA+QgHnB0AAOEADgDwDhC4HQAA",
"6QAMAPANECgeAADtAAQA8AUQkB4AAPMADQDwDRC4HgAA+gANAPANECAfAADBABAA7hASiB8AAMkADwDuDxIYIAAAzQAEAO4FEp8gAADTABAA7hASzCAAANoAEADuEBJcIQAA8QANAPANEOwhAADRABAA7hASVCIA",
"APwADQDwDRDkIgAA3AAQAO4QEkwjAAC/AA0A8g0O3CMAAKEABADyBA43JAAAsAAIAPMIDVMkAAAmIAsA/gsChyQAABMgDQD5DQeSJAAAFCAQAPkQB8AkAACsIA8A8g8O+CQAAA75DvkO+Q75DvkO+Q75DvkO+Q34",
"AAAAAA75DvkO+t+g7636DvrfoAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAJ/gAL/AAAAO+QAf9wAAA/9ABv8QDf///////2Df///////2AAT/MAf/AAAAj+AAr9AAAAv6AA75AAAA/8",
"dC/2AAb////////Qb////////QAP+AAv9QAABP8wB/8QAACf4ADPsAAAAAAA36AAAAAAAA36AAAABN//////sgH////////AX/IA36AE/xX/IA36AE/zX/IA36AAAAX/IA36AAAAH///////wgBN///////QAAAA",
"36AE/yAAAA36AE/zX/IA36AE/zT/IA36AE/yHv///////QA9//////wgAAAA36AAAAAAAA36AAAAAb/+gAAAAE4AC///9gAABv8AD/AF+wAAj/8AH/AF/AAK/+MAD/AF+wHP/SAADP//9y3/wQAAAb/+g+/6AAAA",
"AAAAX/+I7/sQAAAH//Zf///AAACf/0CvYA/xAAv/4wC/YA/yAI/9EACvYA/xAJ+wAABv///AAJkAAAAI7/sgADz/////sQAAAO//////+wAAA////////wAABP8wAAAH/wAABP8wAAAAAAAAAv+RAAAAAAAACf//",
"kQAAAAAAD////6IA/4AAD/hu//+j/4AAD/gAfv///4AAD/gAAH7//+UAD/gAAAB+//+gCv///////9/QAb//////5wWgDvkO+Q75AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAGvoL/6D/xQ/3AP9wD/cA/3AP9wD/cA",
"/3AP9wD/xQv/oBv6D+gA//YI76AM+wDPsAz7AM+wDPsAz7AM+wDPsI76D/9g/oAAB/8AAAAH/wAADqv/jYBP////0Ez///+gAH//8QAB///6AAb/XP4QAFoCsQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAB/2",
"AAAB/2AAr////xr////xAB/2AAAB/2AAAB/2AAAAAAAAAAAAAAAP+A/4D/cP8gxADv///+AO////4AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAP+A/4AAAAAD0AAAAB7QAAAAz9AAAAr/QAAAf/YAAAT/oAAALv",
"wAAADf4QAACv8wAAB/9gAABP+QAAAN/AAAAA7hAAAADTAAAAAACf/////+YACf///////0AN////////kA75AAAAn/+gDvkAABz//6AO+QAD7/jfoA75AF//UN+gDvkI/9IA36AO+r/7EADfoA7//4AAAN+gDv/1",
"AAAA36AN////////kAn///////9AAK//////5gAABP/gAu/+AN//4L///o/7n+AACf4AAJ/gAAn+AACf4AAJ/gAAn+AACf4AAJ/gAAn+AJ//////5gAI////////MA35AAAAAN+ADvkAAAAA36AAAAAAAADfoAAA",
"AAAAAN+gAK///////4AJ////////QA7//////+YADvkAAAAAAAAO+QAAAAAAAA75AAAAAAAADv///////6AO////////oACv/////6EACf//////+gAO+AAAAAf/AA/4AAAAB/8AAAAAAAAH/wAAAAAAAAf/AAAK",
"//////4AAAr//////1AAAAAAAAD/gAAAAAAAAP+AAAAAAAAA/4AP+AAAAAD/gAz///////8wAr//////5gAAAAAAr/MAAAAAHP/zAAAAAd//8wAAAD7///MAAAT//n/zAABv/9FP8wAI//sAT/MAn/+QAE/zAO//",
"//////Lv///////yAAAAAE/zAAAAAABP8wAAAAAAT/MAAAAAAE/zAA7///////+gDv///////6AO+QAAAAAAAA75AAAAAAAADvkAAAAAAAAO///////mAA7///////8wDv///////4AAAAAAAADfoAAAAAAAAN+g",
"DvkAAAAA36AN+QAAAADfgAj///////9AAJ//////5gAAr/////9wAAn//////3AADvkAAAAAAAAO+QAAAAAAAA75AAAAAAAADv//////5gAO////////MA7///////+ADvkAAAAA36AO+QAAAADfoA75AAAAAN+g",
"DvkAAAAA34AJ////////QACv/////+YA//////1AD///////IAAAAAAP9gAAAAAA/3AAAAAAD/cAAAAAAP9wAAAAAA/3AAAAAAD/cAAAAAAP9wAAAAAA/3AAAAAAD/cAAAAAAP9wAAAAAA/3AAAAAAD/cACv////",
"/+cACf///////1AO////////kA75AAAAAN+gDvkAAAAA36AO+QAAAADfkAr///////9gDP///////3AO+QAAAADfkA75AAAAAN+gDvkAAAAA36AO+QAAAADfkAn///////9AAK//////5wABr//////mAAr/////",
"//8wD/gAAAAA/3AP+AAAAAD/gA/4AAAAAP+AD/gAAAAA/4AP////////gAr///////+AAa///////4AAAAAAAAD/gAAAAAAAAP+AAAAAAAAA/3AN////////MAK//////+YAD/gP+A/4AAAAAAAAAAAAAAAAD/gP",
"+A/3D/cP9wAAAAAAAAAAAAAAAA7mD/cP9g/yDUAAAAArAAABn/EAB///AF7/+RDP/7IADv+AAAC//7MAAF3/+hAAB///AAABn/EAAAArAA7/////8Q7/////8Q7/////8QAAAAAAAA7/////8Q7/////8Q7/////",
"8QAAAAAAAAAAAAAAAAowAAAADvogAAAN//kQAACP//cAAAGv/+AAAAb/8QABr//QAI//5wAN//kQAA76IAAACjAAAABv/////9QG///////yAAAAAAD/YAAAAAAP9wAAAAAA/3AAAAAAD/cABd////9gAv/////y",
"AG/////VAAf/AAAAAAAAAAAAAAAAAAAAAAAAf/AAAAAAB/8AAAAAAK//////5wAJ////////QA75AAAAAN+QDvkAAAAA36AO+QXf+yDfoA75L///0N+gDvlfkA3x36AO+V+QDfHfoA75L/////+gDvkF3////6AO",
"+QAAAAAAAA75AAAAAAAACf///////6AAr///////oACf/////+gACf///////3AN////////sA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA75AAAAAM/ADv///////8AO////////wA7////////ADvkAAAAAz8AO",
"+QAAAADPwA75AAAAAM/ADvkAAAAAz8AO///////DAA7///////4ADv///////zAO+gAAAAT/QA76AAAABP9ADvoAAAAE/zAO////////IA7///////+QDv///////8AO+gAAAAC/wA76AAAAAL/ADv///////7AO",
"////////cA7//////+kAAa///////7AJ////////sA7///////+wD/kAAAAAAAAP+QAAAAAAAA/5AAAAAAAAD/kAAAAAAAAP+QAAAAAAAA/5AAAAAAAAD/kAAAAAAAAP+QAAAAAAAA7///////+wCf///////7AB",
"r///////sA7//////+gADv///////3AO////////sA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA75AAAAAM/ADvkAAAAAz8AO////////sA7///////9wDv//////6AAO",
"///////7AO///////7AO///////7AO+gAAAAAAAO+gAAAAAAAO+gAAAAAAAO//////sAAO//////sAAO//////sAAO+gAAAAAAAO+gAAAAAAAO///////7AO///////7AO///////7AO///////7Dv//////+w7/",
"//////sO+gAAAAAADvoAAAAAAA76AAAAAAAO//////sADv/////7AA7/////+wAO+gAAAAAADvoAAAAAAA76AAAAAAAO+gAAAAAADvoAAAAAAAGv/////+cACf///////1AO////////oA/5AAAAAM/AD/kAAAAA",
"AAAP+QAAAAAAAA/5AAAO///AD/kAAA7//8AP+QAADv//wA/5AAAAAM/AD/kAAAAAz8AO////////sAn///////9gAa//////6AAO+QAAAAB/8Q75AAAAAH/xDvkAAAAAf/EO+QAAAAB/8Q75AAAAAH/xDvkAAAAA",
"f/EO////////8Q7////////xDv////////EO+QAAAAB/8Q75AAAAAH/xDvkAAAAAf/EO+QAAAAB/8Q75AAAAAH/xDvkO+Q75DvkO+Q75DvkO+Q75DvkO+Q75DvkO+QAAAAAADPwAAAAAAADPwAAAAAAADPwAAAAA",
"AADPwAAAAAAADPwAAAAAAADPwAAAAAAADPwAAAAAAADPwAAAAAAADPwAAAAAAADPwO+QAAAADPwO////////sK////////YBr//////oAA75AAAADf8w75AAAAr/kA75AAAH/8AA75AAA//hAA75AAHv8gAA75AA",
"z/UAAA7////4AAAA7////4AAAA7/////UAAA75AAr/8gAA75AAC//hAA75AAAM/8AA75AAAB3/kA75AAAAHf8w75AAAAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA75AA",
"AAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA7////////A7////////A7////////A//MAAAAAr/cA//4gAAAI//cA///QAABf//cA///7AAP///cA/5z/gB7/X/cA/5Hf99/3D/cA/5Au//+gD/cA/5AE//wAD/",
"cA/5AAb9EAD/cA/5AACCAAD/cA/5AAAAAAD/cA/5AAAAAAD/cA/5AAAAAAD/cA/5AAAAAAD/cA//MAAAAM/AD//hAAAAz8AP//wAAADPwA///6AAAM/AD/nP9wAAz8AP+R7/UADPwA/5A//yAM/AD/kAX/0Qz8AP",
"+QAI/7DPwA/5AACv+c/AD/kAAA3//8AP+QAAAe//wA/5AAAAP//AD/kAAAAG/8ABr//////nAAr///////9QDv///////6AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP",
"+AAAAADfsA/4AAAAAN+wDv///////6AK////////UAGv/////+gAD///////5wD////////1D////////6D/kAAAAAz8D/kAAAAAz8D/kAAAAAz8D/kAAAAAz8D////////6D////////1D///////5wD/kAAAAA",
"AAD/kAAAAAAAD/kAAAAAAAD/kAAAAAAAAa//////6AAAr///////9gAO////////oAD/gAAAAA37AA/4AAAAAN+wAP+AAAAADfsAD/gAAAAA37AA/4AAAAAN+wAP+AAAAADfsAD/gAAAAA37AA/4AAAAAN+wAO//",
"///////1Cv////////9QGv////////UP///////nAA////////9AD////////6AP+AAAAADPsA/4AAAAAM+wD/gAAAAAz7AP+AAAAADPsA////////+gD////////0AP///////nAA/4AAB//AAAD/gAAAf/wAAP",
"+AAAAI/7AA/4AAAACP+QAa//////5gAK////////QA////////+QD/cAAAAA76AP9wAAAAAAAA/3AAAAAAAAD///////5wAK////////UAGv//////+QAAAAAAAA76AP9wAAAADvoA////////+QCv///////1AB",
"r//////nAK////////8a////////8a////////8QAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAA/4AAAAAN+w",
"D/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AO////////oAr///////9QAa//////6AAf/QAAAAAAB/9wf/YAAAAA",
"Ae/QAO/gAAAAAJ/1AAX/gAAAAC/8AAAM/yAAAAv/MAAAP/oAAAT/oAAAAK/zAADf8QAAAAL/wABv9wAAAAAI/1AO/gAAAAAADv4I/1AAAAAAAG/5/8AAAAAAAADf//MAAAAAAAAE//oAAAAAAAAAC/8gAAAAL/gA",
"AAP/kAAAL/cM/QAACf/gAACP8gf/MAAO//QAAO/AAf+QAF//+gAE/2AAv+AAr/v/AAn/EABv9AH/pf9QD/sAAA/6Bv9A/7Bf9QAACv8M/gCf8b/wAAAF/3/4AE/3/6AAAADv//MADv//QAAAAJ//0AAI//4AAAAA",
"P/9wAAP/+QAAAAAO/yAAAN/zAAAAAAj8AAAAf9AAAB/+IAAACf+Af/0AAAf/0ACv+wAE/+IAAM/5Av/0AAAB7/fv9gAAAAP///kAAAAABf/7AAAAAABf/7AAAAAAP///kAAAAB7/jv9gAAAM/5A//zAACv+wAF/+",
"IAf/0AAAf/0B/+IAAACf+F/7AAAAAN/yCf9wAAAL/2AA3/QAAH/6AAA//iAE/+EAAAf/0C7/MAAAAL/6z/gAAAAAHv//wAAAAAAE//8gAAAAAACP9QAAAAAAAF/yAAAAAAAAX/IAAAAAAABf8gAAAAAAAF/yAAAA",
"AAAAX/IAAAAP////////oA////////+gD////////5AAAAAAAJ/6AAAAAAAb/3AAAAAAAt/0AAAAAABP/SAAAAAAB//BAAAAAACf+QAAAAAAHP9wAAAAAALf5AAAAAAAD////////6AP////////oA////////+g",
"D/+g//oP+AD/gA/4AP+AD/gA/4AP+AD/gA/4AP+AD/+g//rTAAAAAO4QAAAA78AAAABP+QAAAAf/YAAAAK/zAAAADf4QAAAC78AAAABP+QAAAAf/YAAAAK/zAAAADP0AAAAB7QAAAABND/+Q//kA75AO+QDvkA75",
"AO+QDvkA75AO+QDvkA75D/+Q//kP////////kA////////+QP/QA75AK/QAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAD//////CAP//////0AAAAAAF/yAAAAAAX/IP//////8g///////y",
"D///////IP9wAABf8g/3AAAF/yC///////IBr/////8gD/gAAAAAAP+AAAAAAA/4AAAAAAD/gAAAAAAP/////8IA///////QD/gAAAT/IP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/IP//",
"////4A//////wgABv/////8gv//////yD/cAAAAAAP9wAAAAAA/3AAAAAAD/cAAAAAAP9wAAAAAA/3AAAAAAD/cAAAAAAL//////8gG//////yAAAAAADfoAAAAAAN+gAAAAAA36AAAAAADfoAbv////+gT/////",
"/6CP8AAADfoJ/wAAAN+gn/AAAA36Cf8AAADfoJ/wAAAN+gn/AAAA36CP8AAADfoE//////+gBu/////6AAG/////sgC//////8AP9wAABf8Q/3AAAF/yD///////IP//////8g///////yD/cAAAAAAP9wAAAAAA",
"v//////yAb//////IAGv//wK///8D////A/4AAAP///8D////A/4AAAP+AAAD/gAAA/4AAAP+AAAD/gAAA/4AAAP+AAAD/gAAALP////oQDv/////6Av9AAACP4D/0AAAI/wP/QAAAj/A/9AAACP8D/0AAAI/wP/",
"QAAAj/Av9AAACP8A7//////wA8//////AAAAAACP8AAAAAAI/wAG/////+AAb/////oABv////oQD/gAAAAAAP+AAAAAAA/4AAAAAAD/gAAAAAAP/////8IA///////QD/gAAAT/IP+AAABP8w/4AAAE/zD/gAAA",
"T/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zAP9w/3D/cAAA/3D/cP9w/3D/cP9w/3D/cP9w/3D/cAAAr9AAAAr9AAAAr9AAAAeoAAAAr9AAAAr9AAAAr9AAAAr9AAAAr9AAAAr9AAAAr9AAAAr9AA",
"AAr9AAAAr9AAAAr9AAAAr8CP///7CP///1CP//5wAA/4AAAAAAD/gAAAAAAP+AAAAAAA/4AAACRAD/gAAE/+AP+AAD/+IA/4AD//MAD/gC7/QAAP////YAAA////4AAAD////7AAAP+ALv+QAA/4AC7/cAD/gAAu",
"/1AP+AAALv8AD/gAAP+AAA/4AAD/gAAP+AAA/4AAD/gAAP+AAA/4AAD/gAAP+AAA/4AAD/gAAL//0AG//QAP/////////DAA//////////4AD/gAAf9wAC/0AP+AAB/3AAL/UA/4AAH/cAAv9QD/gAAf9wAC/1AP",
"+AAB/3AAL/UA/4AAH/cAAv9QD/gAAf9wAC/1AP+AAB/3AAL/UA/4AAH/cAAv9QAP/////8IA///////QD/gAAAT/IP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zAB",
"v////7IAv//////QD/cAAAX/EP9wAABf8g/3AAAF/yD/cAAAX/IP9wAABf8g/3AAAF/yD/cAAAX/EL//////0AG/////wgAP/////8IA///////QD/gAAAT/IP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AA",
"AE/zD/gAAAT/IP//////4A//////wgD/gAAAAAAP+AAAAAAA/4AAAAAAD/gAAAAAAAfv////+QX//////5Cf4AAADvkK/gAAAO+Qr+AAAA75Cv4AAADvkK/gAAAO+Qr+AAAA75Cf4AAADvkF//////+QB+/////5",
"AAAAAADvkAAAAAAO+QAAAAAA75AAAAAADvkAAa////sL////+w/3AAAAD/cAAAAP9wAAAA/3AAAAD/cAAAAP9wAAAA/3AAAAD/cAAAAP9wAAAAG/////sgDP/////9AP9gAABv8R/2AAAAAAD/////+xAM//////",
"wAG//////wAAAAAAb/Ef9gAABv8Q3//////AAr////+xAA/4AAAP+AAAD/gAAA/4AAAP///8D////A/4AAAP+AAAD/gAAA/4AAAP+AAAD/gAAA/4AAAK///8Ab///A/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/z",
"D/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8gv//////QAb/////CAF/4AAAABf+Az/EAAADf4AP/kAAAb/YACv8gAA79AAAv+wAI/1AAAJ/zAf/AAAAB/8Cf8wAAAAf/f/oAAAAADv//IAAAAABf/4AA",
"AAAAAN/hAAAAL/gAAG/5AABf9Qv+AADf/xAAv+AF/1AE//+AAf+QAO+wC///4Af/MACP8i/7j/cN/QAAL/mf9B/+P/cAAAz//9AJ/+/xAAAG//9gAv//sAAAAP//AAC//1AAAACf+QAAP/4AAAAAP/IAAAz5AAAf",
"/hAADf8wb/0AC/+AAI/7Cf+gAACv/P/AAAAAz//RAAAABP/2AAAAAe//4gAAAM/6/9AAAJ/6CP+gAG/8AAr/gB/+EAAN/zA/9AAACP8D/0AAAI/wP/QAAAj/A/9AAACP8D/0AAAI/wP/QAAAj/A/9AAACP8D/0AA",
"AI/wL/QAAAj/AO//////8ALP/////wAAAAAAj/AAAAAACP8ABf/////gAF/////6AAX////6EA///////zD///////MAAAAC7/8wAAAF//9wAAAI//5AAAAK//0gAAAt//sAAABO//gAAAAP//UAAAAA///////z",
"D///////MACO4H/+C/5wz7AM+wPvsJ/jCf9QHfsAz7AM+wC/5wf/4AjuD/gP+A/4D/gP+A/4D/gP+A/4D/gP+A/4D/gP+A/4D/gP+A/4D+YAD/9ACP+AAO+QAO+QAO/SAF/2AH/2AO/BAO+QAO+QCP+AD/9AD+YA",
"bukgAI///dYgFs/TAAAAAAAAAAAAAAAAAAAAAAAAAM+wAAAAAAH/YAAAAAAG/yAAAAAAAAAAAAAAAAAAAAAAD//////CAA///////QAAAAAABf8gAAAAAAX/IA///////yAP//////8gD///////IA/3AAAF/yAP",
"9wAABf8gC///////IAGv/////yAAAAn+AAAAAADvkAAAAAA/9QAAAAAAAAAAAAAAAAAAAAAb////+yAL//////wA/3AAAF/xD/cAAAX/IP//////8g///////yD///////IP9wAAAAAA/3AAAAAAC///////IBv/",
"////8gX/IK/gDvkAAAAAAAD/cA/3AP9wD/cA/3AP9wD/cA/3AP9wD/cA/3AAAAH/YAAAAABv8gAAAAAK/QAAAAAAAAAAAAAAAAAAAAAb////+yAL//////0A/3AAAF/xD/cAAAX/IP9wAABf8g/3AAAF/yD/cAAA",
"X/IP9wAABf8g/3AAAF/xC//////9ABv////8IAAAAf9wAAAAAG/yAAAAAAr9AAAAAAAAAAAAAAAAAAAAAP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/IL",
"//////0AG/////wgAAAAC/wAAAAAAAAP9wAAAAAAAF/zAAAAAAAAAAAAAAAAn//////oAAn///////9wDf///////7AO+QAAAADPwA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA7////////ADv///////8AO////",
"////wA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA75AAAAAM/AAAAAb/IAAAAAAAv9AAAAAAAA/4AAAAAAAAAAAAAADv//////+wDv//////+wDv//////+wDvoAAAAAAADvoAAAAAAADvoAAAAAAADv/////7AADv",
"/////7AADv/////7AADvoAAAAAAADvoAAAAAAADv//////+wDv//////+wDv//////+wCf4A36Av9QAAAA75AO+QDvkA75AO+QDvkA75AO+QDvkA75AO+QDvkA75AO+QAAAADfsAAAAAAAAf9gAAAAAAAG/yAAAA",
"AAAAAAAAAAABr//////nAAr///////9QDv///////6AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wDv///////6AK////////UAGv/////+gA",
"AAAADfsAAAAAAAAf9gAAAAAAAG/yAAAAAAAAAAAAAAAP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+w",
"Dv///////6AK////////UAGv/////+gAAAf+kQAAAACv//3kAAADAWz9MAAAAAAAAAAAAAAAAAAA//////wgD//////9AP+AAABP8g/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE",
"/zD/gAAAT/MAAF7qMAEAAAAAf//91wAAAAAhBb/lAAAAAAAAAAAAAA//MAAAAM/AD//hAAAAz8AP//wAAADPwA///6AAAM/AD/nP9wAAz8AP+R7/UADPwA/5A//yAM/AD/kAX/0Qz8AP+QAI/7DPwA/5AACv+c/A",
"D/kAAA3//8AP+QAAAe//wA/5AAAAP//AD/kAAAAG/8AAAP98+wAAAA/3z7AAAAD/fPsAAAAAAAAAAAAAAAAAAAD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AA",
"AE/yC//////9ABv////8IAAADPuP8AAAAAAM+4/wAAAAAAz7j/AAAAAAAAAAAAAAD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+w",
"D/gAAAAA37AP+AAAAADfsA7///////+gCv///////1ABr//////oAAAAAAP/QAAAAAA/9AAAAAAAAAAAAAAAAAAAAAAAA/9AAH7////zAE/////+AAn////8MACv0AAAAAAK/QAAAAAAr9AAAAAACf0AAAAAAE//",
"/////zB+//////MP+A/4AAAAAA/3D/gP+A/4D/gP+A/4D/gP+A/4A8/+kA7///cv8Ab7L/AG+w7///cDz/6QAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA/4j/H/YP+I/x/2D///////YP//////9g//////",
"/2AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA////////9wD////////3AP////////cAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAXf/////yAD///////yAH/wAAAAAAAI/wAAAAAAX///////",
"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",
"//cAAAAG+gAAAK/6AAAt+soABP5QugCPsQC6AO/////wAAAAugAAAAC6AAAAALoAT/////8U8gAAAABPIAAAAATyAAAAAE/////4AAAAAAXwAAAAAE8T8gAABfEL////+AAK////gAPyAAAAAE8gAAAABPIAAAAA",
"T/////gE8gAABfBPIAAATxPyAAAF8Qr////4AP///+QAAAAJwAAAAJ0AAAAJ0AAAAJ0AAAAJ0AAAAJ0AAAAJ0AAAAJ0ACv////gD8gAABfFPIAAATxPyAAAF8R/////+BPIAAAXxTyAAAE8T8gAABfAK////+AAL",
"////9wXxAAAG8F8QAABvBfEAAAbwC/////8AAAAABvAAAAAAbwAAAAAG8Bz////3AE8QAAAAAAAAAE8QXxAAAAAAAAAQXxXwWAAAAHUAPfUZ/UDvcADvcAAZ/UAAPfUAAHU////4AAAAAAAAAAA////4AAAAAAAA",
"AAA4AAAC/lAAAs+yAABu8QAF7xAs+yAv5QADgAAAn////SAAAADYAAAADYAAAADYAK///SAvMAAAAAAAAAAAAAAAA/MAAAAK////+APyAAAF8U8l7+NPFPLVB6TxTy1Qe08U8l7///FPIAAAAAPyAAAAAAr/////",
"EAr////4A/IAAAXxTyAAAE8U8gAABPFPIAAATxT/////8U8gAABPFPIAAATxTyAAAE8QP////+MD8wAAC7A/IAAAqwPzAAALsD/////8A/MAAATxPyAAAE8j8wAABPE/////+AAK/////xPyAAAAAE8gAAAABPIA",
"AAAATyAAAAAE8gAAAABPIAAAAAPyAAAAAAr/////EE/////4BPIAAAXxTyAAAE8U8gAABPFPIAAATxTyAAAE8U8gAABPFPIAAAXxT/////gAT/////VPIAAAAE8gAAAATyAAAABP////AE8gAAAATyAAAABPIAAA",
"AE/////1T/////VPIAAAAE8gAAAATyAAAABP////AE8gAAAATyAAAABPIAAAAE8gAAAACv////gD8gAABfFPIAAAAATyAAAAAE8gAI//FPIAAAXxTyAAAF8T8gAABfAK////+ABPIAAAH1TyAAAB9U8gAAAfVPIA",
"AAH1T/////9U8gAAAfVPIAAAH1TyAAAB9U8gAAAfUE8k8k8k8k8k8k8k8k8gAAAAAPYAAAAA9gAAAAD2AAAAAPYAAAAA9gAAAAD29wAAAPbXAAAA9V/////ATyAABfdPIAA/kE8gAesATyAM0ABP//8wAE8gDNAA",
"TyAB6wBPIAA/kE8gAAX3TyAAAAAE8gAAAABPIAAAAATyAAAAAE8gAAAABPIAAAAATyAAAAAE8gAAAABP/////xBPwAAAC/VP+gAAn/VPb3AG9vVPJ/VPgfVPIJ/6AfVPIAvAAfVPIAEQAfVPIAAAAfVPIAAAAfVP",
"wAAAXxT/sAAF8U9vkABfFPJvcAXxTyCPUF8U8gCvNfFPIAC+fxTyAADf8U8gAAHvEAr////3BPIAAAXwTxAAAF8U8QAABfFPEAAAXxTxAAAF8U8QAABfFPIAAAXwC/////cAT/////kE8gAABfFPIAAAXxTyAAAF",
"8U/////5BPIAAAAATyAAAAAE8gAAAABPIAAAAAAK////9wBPIAAAXwBPEAAAXxBPEAAAXxBPEAAAXxBPEAAAXxBPEAAAXxBPIAAAXwAL//////NP////+ATyAAAF8E8gAABfFPIAAAXwT/////gE8gAewABPIABf",
"cATyAACvME8gAADdAAv////3BPEAAAbwXxAAAAAE8QAAAAAL////9wAAAAAG8AAAAABvBfEAAAbwC/////cAv/////oAAMoAAAAAygAAAADKAAAAAMoAAAAAygAAAADKAAAAAMoAAAAAygAATxAAAF8U8QAABfFP",
"EAAAXxTxAAAF8U8QAABfFPEAAAXxTxAAAF8U8gAABfAL////9wBPYAAAAE9QrhAAAA3AAfkAAAfyAAfzAAH4AAANwACuAAAAP2BPUAAAAK4dwAAAAAH98gAAAAAH+QAAAF8gAE+QAA2g+AAK/wAD9AngAPn1AJ4A",
"P0BvHLAOgADaDLBvFfIAB/P1APe8AAAf7gAK72AAAL+QAD/xAAAF8wAA2gAAL6AAAvoAT4AB7AAAb1DNEAAAj74gAAAA32AAAACPviAAAG9QzRAAT4AB7AAvoAAC+gBvQAAAzQCuIACfIADcAF9QAAL6P5AAAAX/",
"wAAAAAnxAAAAAH8AAAAAB/AAAAAAfwAAAF//////AAAAAH/wAAAAn9IAAAG/wQAAAt+gAAAE73AAAAb/UAAABP4wAAAAX/////8AT/BPEE8QTxBPEE8QTxBPEE/wkAAADZAAAD9gAABPQAAAbzAAAI4gAACtEAAA",
"yQAAAYBf4AjgCOAI4AjgCOAI4AjgX+BP/////xB+A/MAAAAAAAAAAAAAAAAAAAAAAF////sAAAAB9AAAAB9V////9V8QAB9U8QAB9Qv///9QTxAAAATxAAAATxAAAAT///+wTyAAD1TxAAD2TxAAD2TxAAD2TyAA",
"D1T////AC////1TxAAAAXxAAAAXxAAAAXxAAAATxAAAAC////1AAAAB/AAAAB/AAAAB/A+////CrAAB/C7AAB/C7AAB/C7AAB/CrAAB/A+////AL///7BPEAAfRfEAAfVf////VfEAAABPEAAAAL////UAr/808g",
"AF8QAF//818QAF8QAF8QAF8QAF8QAF8QABz///kG8AAD8n8AAD838AAD838AAD828AAD8xz///8wAAAD8wAAAD8gL///kE8QAAAE8QAAAE8QAAAE////sE8gAA9U8QAA9k8QAA9k8QAA9k8QAA9k8QAA9l8QACgF",
"8V8V8V8V8V8V8QAA5wAAAAAAEAAA5wAA5wAA5wAA5wAA5wAA5wAA5wAA5wAA93//0k8QAAAE8QAAAE8QAAEE8QAd0U8QDOEE8QviAE//9AAE8QvRAE8QDNEE8QAM0V8QXxBfEF8QXxBfEF8QXxBPEAv8T//////3",
"BPIAXxAG8E8QBfEAXwTxAF8QBfBPEAXxAF8E8QBfEAXwTxAF8QBfAE////sE8gAA9U8QAA9k8QAA9k8QAA9k8QAA9k8QAA9gC///+wTxAAH0XxAAH1XxAAH1XxAAH1TxAAH0C///+wBP///7BPIAAPVPEAAPZPEA",
"APZPEAAPZPIAAPVP///8BPEAAABPEAAABPEAAABO////C6AAB/C6AAB/C6AAB/C6AAB/C6AAB/BO////AAAAB/AAAAB/AAAAB/AL//+U8QAAXxAABfEAAF8QAAXxAABfEAAAC///+gXwAALzXwAAAADP//+wAAAA",
"L0XxAAL0C///+wBfEABfEABfEABf//NfEABfEABfEABfEABPEAAL//NfEAAPVfEAAPVfEAAPVfEAAPVfEAAPVfEAAPVPEAAfQK///7B/IAAA2w6gAAbzBvIADbAA6wBvIABvMOoAAA238gAABf+QAAAA3yAAXyAB",
"/gAD9A+AB/9gCeAJ4A3N0A6QBPRPVvRPMADargD7rQAAj/kAn/gAAC/yAC/yAAAMwAAL0AAvoACvIF+Aj1AAn6+AAADPsAAADfwAAAr4+QAG9wf2A/oACvJ/AAA/N/AAA/N/AAA/N/AAA/N/AAA/N/AAA/NvAAA/",
"MM////MAAAA/MAAAA/IC///5AE////9gAABO9AAAf+QAAb/BAAPvgAAD/kAAAE////9gCPEfgC9AXzC6AE9AL0AfgAjxTxTxTxTxTxTxTxTxTxTxTxTxXlAb0AjgB/IA1wfxCOAb0F5Qn5EhF+wAAAAAAAAAAAAA",
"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",
"AAB5AAoA+AoLRA8AAHoACgD4Cgh7DwAAewAEAPYECqMPAAB8AAMA9AMOtw8AAH0ABAD2BArMDwAAfgAGAPsGBeAPAADhAAoA9AoM7w8AAOkACQDzCQ0rEAAA7QADAPQDDGYQAADzAAoA8woNeBAAAPoACgDzCg25",
"EAAAwQAMAPIMDvoQAADJAAsA8gsOThEAAM0AAwDyAw6bEQAA0wAMAPIMDrARAADaAAwA8gwOBBIAAPEACgD0CgxYEgAA0QAMAPIMDpQSAAD8AAoA9QoL6BIAANwADADzDA0fEwAAvwAJAPYKCm0TAAChAAMA9gMK",
"nxMAALAABgD2BgquEwAAJiAIAP4IAswTAAATIAoA+woF1BMAABQgDAD7DAXtEwAArCALAPYLCgsUAAA/U/U/U/U/U/U/UEE/U/Uvf2L39gAAAAAAAAAAAAAAAAAAAAAAAAAAAADoAG8QAF8gDLAv/////7L/////",
"+wA/UArQAAngAfYAj//e//9I//////QH8QDpAADLAE8wAAAAP0AAAAAD9AAAG/////wn//////iPAD9AAAjwA/QAAH/////8Ec/////3AAA/QA+QAAP0APmP/////3LP////wQAAP0AAAAAD9AAACf/BAAAbAD4A",
"twAD7gBeAKkAX+IAPgC3B/wQAAn/wa+gAAAAABz3b/0wAAPvQPMHsABf4gHyBtAC/BAA8wewAqAAAG/+MALf///6AACv////9AAL0AAAL2AArQAAAAAAC7pAAAAABPQGtQCKAE9AAHx70AT0AAAH/iA///////9g",
"n////+NXL1L1AAAAAAAAAAAAAAAACfI/oU8wTzBPME8wTzBPMD+hCfI/gBrxBfMF8wXzBfMF8wXzGvE/gABfMAJm9GGP//9QT/4wCPv2AGkLUAAAAAAAAAAAAAAAAAAAAMwAAMwAz//9z//9AMwAAMwAAAAAT0T0",
"TyOAL///Yv//9gAAAAAAAAAAAAAAT0T0AAAAYwAABPMAAC6QAAHbAAAM0QAAriAAB/QAAF9gAADoAAAAoAAAAAj////+QC//////wD9QAAG/4D9QAD674D9QB/cK4D9RvjAK4D+OsQAK4D/3AAAK4C//////wAj/",
"///+QACfoG/6T72kUNoADaAA2gANoADaAA2gANoJ/////kAv/////8AAAAAACuAAAAAACuAI/////8Af/////kA/UAAAAAA/UAAAAAA//////+A//////+AK////+wA//////1AAAAAAL2AAAAAAL2AAf////1AA",
"f////7AAAAAAC9AAAAAAC9A//////8AK/////jAAAAC/QAAADP9AAAHPv0AAHfZPQAHeME9ALcEAT0Df/////O/////8AAAAT0AAAABPQD//////4D//////4D9QAAAAAD9QAAAAAD/////+QD//////wAAAAAAK",
"4AAAAAAK4C//////wAn////+QAj////zAv////8wP1AAAAAD9QAAAAA//////kP//////D9QAAAK4/UAAACuL//////Aj////+T////7D/////UAAAAfcAAAAfcAAAAfcAAAAfcAAAAfcAAAAfcAAAAfcAAAAfcI",
"/////kAv/////9A/UAAACuA/UAAACtAf/////7AfUAAACsA/UAAACuA/UAAACuAv/////8AI/////kAJ/////TA//////7BPMAAAC8BPMAAAC8A//////8AJ/////8AAAAAAC8AAAAAAC8Av/////7AH/////TBP",
"RPQAAAAAAABPRPRPNPMAAAAAAAAVFPNPJJAAAEoAAq/AGP9wDvkQAO+RAACP9wAAKvwAAAOgL////xL////xL////xL////xAAAAAAAAAAAAKRAAAv9wAAKv5QAAPPgAA8+AKv5QL/cAApEAAJ////+An/////IA",
"AAAF8wAAAAXzAF7///IA7///kAD3AAAAAAAAAAAA9wAAAAD3AAAACP////5AL//////QP1AAAArgP1Lf+grgP1mgDzrgP1mgD0rgP1Lf///gP1AAAAAAL//////gCP/////gCP////5AH//////QP1AAAArgP1AA",
"AArgP1AAAArgP//////gP//////gP1AAAArgP1AAAArgP1AAAArgL/////sAL/////9gL1AAAA9wL1AAAA9wL/////9gL//////AL1AAAArgL1AAAArgL//////QL/////5ACP/////QL//////QP1AAAAAAP0AA",
"AAAAP0AAAAAAP0AAAAAAP0AAAAAAP1AAAAAAL//////QCP/////QP/////5AP//////QP1AAAArgP1AAAArgP1AAAArgP1AAAArgP1AAAArgP1AAAArgP//////QP/////5AP/////8D//////A/UAAAAAP1AAAA",
"AD////+AA/////gAP1AAAAAD9QAAAAA//////wP/////8D//////A//////wP1AAAAAD9QAAAAA/////gAP////4AD9QAAAAA/UAAAAAP1AAAAAD9QAAAAAI/////lAv/////9A/UAAAAAA/QAAAAAA/QAAP/9A/",
"QAAP/9A/QAAACtA/UAAACtAv/////8AI/////jA/UAAABvE/UAAABvE/UAAABvE/UAAABvE///////E///////E/UAAABvE/UAAABvE/UAAABvE/UAAABvE/U/U/U/U/U/U/U/U/U/UAAAAAbyAAAAAG8gAAAABv",
"IAAAAAbyAAAAAG8gAAAABvIAAAAAby+QAAAG8t//////FO////9wP1AAAL9D9QAAr2A/UACPgAP1AH+wAD///9AAA////QAAP1AH+wAD9QAI+AA/UAAK9gP1AAAL8z9QAAAAA/UAAAAAP1AAAAAD9QAAAAA/UAAA",
"AAP1AAAAAD9QAAAAA/UAAAAAP//////j//////4/4QAAAe8z/8AAAN/zP5+gAL+fM/R/gI908z9An6+QTzP0AL+wBPM/QAGxAE8z9AAAAATzP0AAAABPM/QAAAAE8z/hAAAK0D/8AAAK0D+foAAK0D9H+AAK0D9A",
"n2AK0D9AC/QK0D9AAN4q0D9AAC7b0D9AAAP/0D9AAABf0An////+QC//////wE9AAAAL0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAL0C//////wAn////+QD/////+M//////8P1AAAArT9AAAAK0/UAAA",
"CtP//////D/////+M/QAAAAAP0AAAAAD9AAAAAAJ/////kAC//////wAT0AAAAvQBPQAAACtAE9AAAAK0AT0AAAArQBPQAAACtAE9AAAAL0AL///////EJ//////8T/////+MD//////sD9AAAAK0D9AAAAK0D9A",
"AAAK0D//////sD/////+MD9AAH+AAD9AAAf4AD9AAAB/cAn////+QD//////wE8wAAAAAE8wAAAAAD/////9MAn/////sAAAAAALwAAAAAALwE//////sAr////9ML//////W//////1AAB/EAAAAAfxAAAAAH8Q",
"AAAAB/EAAAAAfxAAAAAH8QAAAAB/EAAAAAfxAABPQAAACtBPQAAACtBPQAAACtBPQAAACtBPQAAACtBPQAAACtBPQAAACtBPQAAAC9Av/////8AJ/////kA/gAAAAAb1CvIAAAAOwAH6AAAAjzAAf0AAAvkAAA3Q",
"AAvxAAAF9gBPcAAAAL4Q3QAAAAAvl/QAAAAACf+wAAAAAAHvIAAAX0AAC/MAAM0A6gAB/5AAL3AJ8AB/zwAI8QA/YA3E9QDbAADcA/YOsD9QAAjxnxCPGfAAAC+OoAL3+gAAAM/0AAz/QAAABv4AAH/gAAAAD5AA",
"AfgAAC/AAAB/cE+wAF+QAG+AP8AAAJ9+0QAAAL/iAAAAC/4gAAAJ9+0QAAb4A/sABPsABfkC/QAAB/dvYAAAL6AK8wAB3QAA3hAL8wAAP8CPcAAABvv7AAAAAK/hAAAAAC9gAAAAAB9gAAAAAB9gAAAAAB9gAABP",
"/////8BP/////7AAAAABygAAAAA+cAAAAAbkAAAAAKwQAAAALZAAAAAE5gAAAAA//////8BP/////8BP8k/yT0BPQE9AT0BPQE9AT/JP8qAAAADoAAAAX2AAAAfzAAAAriAAAAzRAAAB2wAAAC+QAAAE8gAAAGNP",
"8k/yBvIG8gbyBvIG8gbyT/JP8k//////0E//////0G8S9QAAAAAAAAAAAAAAAAAAAAAAAE////5QT////+AAAAAI8E/////wT/////BPMAAI8C/////wCf////BPQAAAAE9AAAAAT0AAAABP///+YE/////wT0AA",
"CPBPQAAI8E9AAAjwT0AACPBP////8E////5gCf////A/////8E8wAAAATzAAAABPMAAAAE8wAAAAP/////AJ////8AAAAA+QAAAA+QAAAA+S3///+Z////+a0AAA+a0AAA+a0AAA+a0AAA+Z////+S3///+QCf//",
"/lA/////4E8wAAjwT/////BP////8E8wAAAAP/////AJ////8An/+T//+U9AAE//+U//+U9AAE9AAE9AAE9AAE9AAE9AAAv///5AX////8BvEAAL0G8QAArQbxAACtBvEAAL0F/////QC////9AAAAAL0AD////A",
"AP///kBPQAAAAE9AAAAAT0AAAABP///+UE/////wT0AACPBPQAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwTzTzAgTzTzTzTzTzTzTzTzAAANoAANoAAKgAANoAANoAANoAANoAANoAANoAANoAANoAANqv//ev/8FP",
"QAAABPQAAABPQAAERPQACfZPQAj3BPQH+QBP//sABP//4gBPQG/RBPQAb8BPQABvoE8wBPMATzAE8wBPMATzAE8wBPMAT0AD//EJ/xBP//////5QT///////4E9AAOoACfBPQADpAAjwT0AA6QAI8E9AAOkACPBP",
"QADpAAjwT0AA6QAI8E////5gT/////BPQAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwT0AACPAJ///+UD/////gTzAACPBPMAAI8E8wAAjwTzAACPA/////4An///5QT////mBP////8E9AAAjwT0AACPBPQAAI8E9A",
"AAjwT/////BP///+YE9AAAAAT0AAAABPQAAAAC3///+K////+L0AAA+LwAAA+LwAAA+L0AAA+K////+C3///+AAAAA+AAAAA+AAAAA+ACf//8T////FPQAAATzAAAE8wAABPMAAATzAAAE8wAAAJ///+UD/////g",
"XzAAAAA////+QAr////QAAAACfBP////0Ar///5AT0AAT0AAT0AAT//5T//5T0AAT0AAT0AAT0AAP//5Cf/5T0AACPBPQAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwP////+AJ///+YG9QAAA/cN0AAAzgBPYABfUA",
"C+AA7AAAP4B/MAAAnz+gAAAB//IAAAAI+AAAX0AAn5AAT0DrAB//EAvgCPIH+fgB+AAfgO0N8H8gAL5vYG99wAAF//AA7/YAAA74AAf/AAAAjyAAH6AAL9AAP8AE+wHtEABvneIAAAj/MAAACf9AAAB/fPIABPoB",
"7hAvwAA/wG8QAArQbxAACtBvEAAK0G8QAArQbxAACtBvEAAK0F/////QC////9AAAAAK0AD////AAP///kBP////8E/////gAAABqhAAAE1gAAAIwgAAAscAAAAv////8E/////wBvUPwh9wH3CtIJ4wH3AfcA/C",
"BvVPRPRPRPRPRPRPRPRPRPRPRPRPRPRPcCvwBvIG8gHbAuoG8gbyK/FPcJ+jERBd8wAAAAAAAAAAAAAAngAAAADaAAAAAAAAAAAAAAAAT////lBP////4AAAAAjwT/////BP////8E8wAAjwL/////AJ////8AAC",
"9QAAAG8QAAAAAAAAAAAAAAAAAAAAn///5T/////k8wAAj0/////0/////08wAAAD/////wn////wDpL1AAAATzTzTzTzTzTzTzTzAADLAAAAAfcAAAAAAAAAAAAAAAAAAAAAAAn///5QP////+BPMAAI8E8wAAjw",
"TzAACPBPMAAI8D/////gCf///lAAAMsAAAAA9wAAAAAAAAAAAAAAAAAAAAAAT0AACPBPQAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwP////+AJ///+YAAADLAAAAAAD3AAAAAAAAAAAAAAAAAAAAj////+QB//////",
"0D9QAAAK4D9QAAAK4D9QAAAK4D//////4D//////4D9QAAAK4D9QAAAK4D9QAAAK4AAATzAAAAAI8AAAAAAAAAAAAAAAAAA//////wP/////8D9QAAAAA/UAAAAAP////4AD////+AA/UAAAAAP1AAAAAD//////",
"A//////wH2XyAAAAP1P1P1P1P1P1P1P1P1P1AAANoAAAAAAfYAAAAAAAAAAAAAAAAAAACf////5AL//////AT0AAAAvQT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAAvQL//////ACf////5AAAANoAAAAAAf",
"YAAAAAAAAAAAAAAAAAAAT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAAvQL//////ACf////5AAH+0AQAAEEz1AAAAAAAAAAAAAABP///+YE/////wT0AACPBPQAAI8E9AAAjw",
"T0AACPBPQAAI8E9AAAjwAAn6MRAAAAEF3zAAAAAAAAAAAAAAAAAAP+EAAArQP/wAAArQP5+gAArQP0f4AArQP0CfYArQP0AL9ArQP0AA3irQP0AALtvQP0AAA//QP0AAAF/QAB9rwAAAH2vAAAAAAAAAT0AACPBP",
"QAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwP////+AJ///+YAAC9csAAAAC9csAAAAAAAAAAE9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAL0C//////wAn////+QAAAAPgAAAAA",
"+AAAAAD4AC3///YAn///sAC8AAAAALwAAAAAvAAAAACv////8C3////wT0T0FBT0T0T0T0T0T0T0Cv+wTgC3bQC4TgC3Cv/AAAAAAAAAAAAAAAAAAAAAT0vD9E9Lw/RP////8k/////yAAAAAAAAAAAAAAAAAAAA",
"T//////AT//////AAAAAAAAAAAAAAAAAAAAAAAAAAH////+AD/////gB9gAAAAj/////AI/////wCP////8Aj/////AAH2AAAAAA/////4AH////+AQMcwBvGgAAIAAFAAAFAAAAAAAhAAQA9AQMAAAAACIABgD0",
"BgwYAAAAIwANAPUNCzwAAAAkAA0A8w0PhAAAACUADwD0DwzmAAAAJgAPAPQPDEABAAAnAAQA9AQMmgEAACgABAD0BAyyAQAAKQAEAPQEDMoBAAAqAAgA9AgM4gEAACsABwD4BwgSAgAALAADAP4DBC4CAAAtAAgA",
"+ggGNAIAAC4AAwD+AwJMAgAALwAIAPQJDE8CAAAwAA0A9A0MhQIAADEABgD0BgzTAgAAMgANAPQNDPcCAAAzAA0A9A0MRQMAADQADAD0DAyTAwAANQANAPQNDNsDAAA2AA0A9A0MKQQAADcACwD0Cwx3BAAAOAAN",
"APQNDLkEAAA5AA0A9A0MBwUAADoAAwD2AwpVBQAAOwADAPYDDGQFAAA8AAgA9wgJdgUAAD0ACgD5CgeaBQAAPgAIAPcICb0FAAA/AAsA9AsM4QUAAEAADQD0DQwjBgAAQQANAPQNDHEGAABCAA0A9A0MvwYAAEMA",
"DQD0DQwNBwAARAANAPQNDFsHAABFAAwA9AwMqQcAAEYADAD0DAzxBwAARwANAPQNDDkIAABIAA4A9A4MhwgAAEkABAD0BAzbCAAASgAMAPQMDPMIAABLAA0A9A0MOwkAAEwADAD0DQyJCQAATQAPAPQPDNcJAABO",
"AA0A9A0MMQoAAE8ADQD0DQx/CgAAUAANAPQNDM0KAABRAA4A9A4MGwsAAFIADQD0DQxvCwAAUwANAPQNDL0LAABUAAwA9AwMCwwAAFUADQD0DQxTDAAAVgAQAPQQDKEMAABXABMA9BMMAQ0AAFgADQD0DQxzDQAA",
"WQANAPQNDMENAABaAA0A9A0MDw4AAFsABAD0BAxdDgAAXAAIAPQJDHUOAABdAAQA9AQMqw4AAF8ADQAADQLDDgAAYAADAPADENAOAABhAAsA9wsJ6A4AAGIACwD0CwwaDwAAYwALAPcLCVwPAABkAAsA9AsMjg8A",
"AGUACwD3CwnQDwAAZgAHAPQHDAIQAABnAAsA9wsNLBAAAGgACwD0Cwx0EAAAaQADAPQDDLYQAABqAAT99AcQyBAAAGsACgD0CwwAEQAAbAAFAPQFDEIRAABtABAA9xAJYBEAAG4ACwD3CwmoEQAAbwALAPcLCdoR",
"AABwAAsA9wsNDBIAAHEACwD3Cw1UEgAAcgAIAPcJCZwSAABzAAsA9wsJxRIAAHQABwD0Bwz3EgAAdQALAPcLCSETAAB2AA0A9w0JUxMAAHcAEQD3EQmOEwAAeAALAPcLCdsTAAB5AAsA9wsNDRQAAHoACwD3CwlV",
"FAAAewAFAPQFDIcUAAB8AAMA8wMPpRQAAH0ABQD0BQy8FAAAfgAGAPoHBtoUAADhAAwA8gwO7xQAAOkACgDyCw5DFQAA7QADAPIEDpAVAADzAAsA8gsOrBUAAPoACwDyCw75FQAAwQANAPANEEYWAADJAAwA8AwQ",
"rhYAAM0ABADwBBAOFwAA0wANAPANEC4XAADaAA0A8A0QlhcAAPEACwDzCw3+FwAA0QANAPEND0YYAAD8AAsA8wsNqBgAANwADQDxDQ/wGAAAvwALAPQLDFIZAAChAAMA9AMMlBkAALAABwD0BwymGQAAJiAJAP4J",
"AtAZAAATIAsA+gsG2RkAABQgDQD6DQb6GQAArCANAPQNDCEaAAAfoB+gH6AfoB+gH6AfoB+gBTAAAB+gH6Afq/Afq/Afq/AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAG9QA/gAAAzgAK8QD///////MP//",
"////8wAL8ACPIAAA+gAN0AAAX3EC+AAH///////Af//////8AD9wAfoAAArxAH9AAAAAAAnyAAAAn/////5AT//////+B/QAnyAL8H9ACfIAAAf0AJ8gAABP/////+QAn//////gAAAJ8gC/AAAAnyAK8X9ACfIA",
"vwT//////+AJ/////+QAAACfIAAAAAAJ8gAAAAbv9wAAADgB8wHzAABfoD8gD1AAf/QD8gD1AJ/iAB8wHzC/0QAAbv9xz7AAAAAAAu+QAAAAAATvgE3/sQAF/2ANgAyAB/9AAPcAygDuIAANgAyACxAAAE3/wQCv",
"////0gAAX//////AAAj0AAAA3gAAjzAAAAAAAAb3AAAAAAAAr/1QAAAAAC+jv9UAO0AC+QA7/EX2AC+QAATP72AC+QAAAE3+UA///////+9QXv////+QdR+gH6AfoAAAAAAAAAAAAAAAAAAAAAAAAAXpD/cvkC+Q",
"L5AvkC+QL5AvkC+QD/cG6R+wHfcB+gH6AfoB+gH6AfoB+gH6HfcfsAAPwAACD8AwX9/u8jv//6IAz/oAB/rPUAPBKyAAAAAAAAAAAAAAAAAAAAAAAAAAAABvQAAG9AC///+r///6AG9AAAb0AAAAAAAAAAAvkvkv",
"crAf///1H///9QAAAAAAAAAAAAAAAAAAAAAvkvkAAAAGMAAAA/QAAAHuEAAAzzAAAJ9QAABvgAAAP7AAAB7RAAAM8wAACfUAAADoAAAACgAAAAAE7/////kA7//////0H6AAAAf/YfoAAAn+9x+gABz6X3H6AC34",
"BPcfoE71AE9x+m/jAAT3H+/SAABPcf+xAAAF9g7//////0Be/////5AAL/UB3/UL/fWPtvUABvUABvUABvUABvUABvUABvUABvUABvUE7/////kA7//////0H6AAAABfYAAAAAAE9wAAAAAAX2BO//////QO////",
"//kB+gAAAAAAH6AAAAAAAfoAAAAAAB///////3H///////cF7////9IA//////+wL5AAAADeAAAAAAAN4AAAAAAA3QAB/////8AAH/////8wAAAAAAb1AAAAAABfYvkAAAAG9Q7//////zBe/////4AAAAAM9wAA",
"AAHP9wAAAB3/9wAAAt/G9wAALvoE9wAD73AE9wA/9AAE9wDv//////Lv//////IAAAAE9wAAAAAE9wAAAAAE9wAf//////9x///////3H6AAAAAAAfoAAAAAAB+gAAAAAAH//////5Af//////9AAAAAAAX2AAAA",
"AABPcfoAAAAF9g7//////0BO/////5AE7////4AA7/////gAH6AAAAAAAfoAAAAAAB+gAAAAAAH//////5Af//////9B+gAAAAX2H6AAAABPcfoAAAAF9g7//////0Be/////5D/////sA//////cAAAAAH6AAAA",
"AB+gAAAAAfoAAAAAH6AAAAAB+gAAAAAfoAAAAAH6AAAAAB+gAAAAAfoAAAAAH6AE7/////kA7//////1H6AAAABfcfoAAAAE9x+gAAAAX2Df//////MP//////9R+gAAAAX2H6AAAABPcfoAAAAF9g7//////0Be",
"/////5AG7/////cB///////yL5AAAABvU/gAAAAG9S+QAAAAb1H///////UG7/////9QAAAAAAb1AAAAAABvUAAAAAAG9Q///////yBe/////4AvkvkAAAAAAAAAAAAvkvk/g/gAAAAAAAAAAAAsY/g/YrAAAAWA",
"AAPPoAK/+RCP+yAA73AAAI/6IAACr/kQAAPPoAAABYAf////9B/////0AAAAAAAf////9B/////0AAAAAAAAAAAAAAogAAAP+RAABM/3AAAF7+QAAB34AAXv0wPP5wAP+RAACyAAAI/////5CP/////1AAAAAD+A",
"AAAAA/gAAAAAP4AAAAAD+AAs////UAr///+QAM8AAAAAAAAAAAAAzwAAAAAM8AAAAATv////+ADv//////QfoAAAAF9h+gAAAAT3H6Bu/5BPcfoPUA9U9x+i9AD3T3H6D1APdPcfoG7///9x+gAAAAAADv//////",
"cF7/////9wTv////+QDv//////QfsAAAAF9x+gAAAAT3H6AAAABPcfoAAAAE9x///////3H///////cfoAAAAE9x+gAAAAT3H6AAAABPcfoAAAAE9x//////0wH//////9AfsAAAAM8B+gAAAAzwH7AAAADPAf//",
"////4B///////1H7AAAABPcfoAAAAE9x+wAAAAT3H///////Qf//////kATv/////2D///////YfoAAAAAAB+gAAAAAAH6AAAAAAAfoAAAAAAB+gAAAAAAH6AAAAAAAfoAAAAAAB+gAAAAAAD///////YF7/////",
"9h//////+QH///////QfsAAAAF9x+gAAAAT3H6AAAABPcfoAAAAE9x+gAAAAT3H6AAAABPcfoAAAAE9x+wAAAAX3H///////Qf//////kB//////9x//////9x+gAAAAAB+gAAAAAB+gAAAAAB/////8AB/////8",
"AB+gAAAAAB+gAAAAAB+gAAAAAB//////9x//////9x//////9x//////9x+gAAAAAB+gAAAAAB+gAAAAAB/////8AB/////8AB+gAAAAAB+gAAAAAB+gAAAAAB+gAAAAAB+gAAAAAAXv////+AD///////MfoAAA",
"AF9h+gAAAAAAH6AAAAAAAfoAAAAAAB+gAAD//2H6AAAP//YfoAAAAF9h+gAAAAX2D///////QF7/////kB+gAAAAD7AfoAAAAA+wH6AAAAAPsB+gAAAAD7AfoAAAAA+wH///////sB///////7AfoAAAAA+wH6AA",
"AAAPsB+gAAAAD7AfoAAAAA+wH6AAAAAPsB+gH6AfoB+gH6AfoB+gH6AfoB+gH6AfoAAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+f0AAAAC+d//////9k3/////",
"oB+gAAAH/AH6AAAE/hAfoAAC/zAB+gAB32AAH6AAv5AAAf///8AAAB////wAAAH6AAv5AAAfoAAd9gAB+gAAL/MAH6AAAE/hAfoAAAB/wB+gAAAAAAH6AAAAAAAfoAAAAAAB+gAAAAAAH6AAAAAAAfoAAAAAAB+g",
"AAAAAAH6AAAAAAAfoAAAAAAB+gAAAAAAH///////cf//////9x/1AAAACP8B//MAAAX/8B/f4gAD/+8B+n/QAu9M8B+gn7HfcM8B+gDP75AM8B+gAd/AAM8B+gACwQAM8B+gAAAAAM8B+gAAAAAM8B+gAAAAAM8B",
"+gAAAAAM8B/1AAAAX2H/8wAABfYf3+EAAF9h+n+wAAX2H6CvkABfYfoA32AF9h+gAu8wX2H6AAT+FfYfoAAH/F9h+gAACv32H6AAAAz/YfoAAAAe9gXv////+AD///////MvoAAAAG9i+QAAAAX2L5AAAABfYvkA",
"AAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+gAAAAb2D///////MF7/////gB//////+AH///////MfoAAAAF9h+gAAAAX2H6AAAABfYfoAAAAF9h///////0H//////4AfoAAAAAAB+gAAAAAAH6AAAAAAAfoAAAAA",
"AAXv////+AAP//////8wL6AAAABvYC+QAAAAX2AvkAAAAF9gL5AAAABfYC+QAAAAX2AvkAAAAF9gL5AAAABfYC+gAAAAb2AP///////9Be///////S//////+AL///////MvoAAAAF9i+QAAAAX2L5AAAABfYvoA",
"AAAF9i///////zL//////4AvkAAK+QAC+QAADPcAL5AAAB31AvkAAAAu8wXv////9wD///////IvkAAAAG9T+AAAAAAAL5AAAAAAAP//////cAbv/////zAAAAAABvUAAAAAAG9S+QAAAAb1D///////IF7/////",
"cL///////b///////QAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAC+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L5",
"AAAABfYvkAAAAF9i+gAAAAb2D///////MF7/////gC/QAAAAAAr0CfYAAAAAP7AB/gAAAADPMACPcAAABfoAAA7xAAAN8QAABvkAAH+AAAAA3yAB7gAAAABPsAj2AAAAAAv0L9AAAAAAAvyvUAAAAAAAn/wAAAAA",
"AAAf8wAAAE+QAACvgAAAvxDuAAAP/gAAH8AJ9AAF//MABvYAP5AAv2+QAM8QAN8AH8DuAB+wAAj1BvYJ9Af2AAAvoM8QP5DPAAAA3y+wAN8voAAAB/z2AAj89QAAAC//AAAv/wAAAADPoAAA36AAAAAG9QAAB/QA",
"AB7zAAAD/hBP4gAC70AAf9AA32AAAK+wv6AAAADP38AAAAAB7+EAAAAAHv4QAAAADP38AAAACvsL+QAAB/0ADfYABP4gAC70Ae8wAAA/4W+gAAAAz0CvcAAAn4AB70AAb9AABP4gP/IAAAj8HvYAAAAN//sAAAAA",
"L/4QAAAAAI9gAAAAAAb1AAAAAABvUAAAAAAG9QAAAAAAb1AAAD///////1P///////UAAAAACPwQAAAACvoAAAAAHPgAAAAALvYAAAAAT/QAAAAAb9IAAAAAj8EAAAAAr6AAAAAAP///////U///////9S/5L/kv",
"kC+QL5AvkC+QL5AvkC+QL/kv+ZAAAAAOgAAAAK9QAAAAzyAAAAHtEAAAA/sAAAAG+AAAAAn1AAAADPIAAAAe0QAAAD8wAAAAYz/5P/kC+QL5AvkC+QL5AvkC+QL5P/k/+S///////2L///////ZvUvgPwAAAAAAA",
"AAAAAAAAAAAAAAAAAAAv////5wL/////8gAAAAB/Qv/////0L/////9C+QAAB/QvkAAAf0D/////9AXv////QC+QAAAAAvkAAAAAL5AAAAAC/////3Av/////yL5AAAH9C+QAABvQvkAAAb0L5AAAG9C+QAAB/Qv",
"/////yL/////cAbv////Mf/////zP5AAAAAD+AAAAAA/gAAAAAP4AAAAAD+QAAAAAf/////0Bu////9AAAAAAO0AAAAADtAAAAAA7QG/////0I/////9CvEAAA/QrxAAAO0K8QAADtCvEAAA7QrxAAAP0I/////9",
"Ab/////QBu///+cB//////I/kAAAf0P/////9D//////Q/gAAAAAP5AAAAAB//////QG7////0AG7/9g///2L5AAAv//9i///2L5AAAvkAAC+QAAL5AAAvkAAC+QAAL5AAAI////5AP/////8F9gAACvFfYAAArx",
"X2AAAK8V9gAACvFfYAAArxP/////8Qj/////EAAAAArxAAAAAK8QC/////AAv///5QAvkAAAAAL5AAAAAC+QAAAAAv////9wL/////8i+gAAB/QvkAAAb0L5AAAG9C+QAABvQvkAAAb0L5AAAG9C+QAABvQvkvkE",
"IvkvkvkvkvkvkvkvkvkAAK8QAArxAAAjAAAK8QAArxAACvEAAK8QAArxAACvEAAK8QAArxAACvEAAK8QAAvw///9D//9MC+QAAAAAvkAAAAAL5AAAssS+QAC70AvkAHfUAL5AM9wAC///5AAAv//+gAAL5Ad9wAC",
"+QAe9QAvkAA/8wL5AABP4S+QAvkAL5AC+QAvkAL5AC+QAvkAL5AC+QAf/6Bu+i////////wgL////////6AvoAAfsAAOwC+QAA+wAA7AL5AAD7AADsAvkAAPsAAOwC+QAA+wAA7AL5AAD7AADsAvkAAPsAAOwC//",
"///3Av/////yL6AAAH9C+QAABvQvkAAAb0L5AAAG9C+QAABvQvkAAAb0L5AAAG9ABu///+cB//////I/kAAAjzP4AAAH9D+AAAB/Q/gAAAf0P5AAAH8x//////IG7///5wAv////9wL/////8i+QAAB/QvkAAAb0",
"L5AAAG9C+QAABvQvkAAAf0L/////8i/////3AvkAAAAAL5AAAAAC+QAAAAAvkAAAAAAb/////An/////wL8QAAD8C/AAAA/AvwAAAPwL8AAAD8C/EAAA/An/////wBz////8AAAAAA/AAAAAAPwAAAAAD8AAAAAA",
"/AAG7///Ef////EvkAAAAvkAAAAvkAAAAvkAAAAvkAAAAvkAAAAvkAAAAAfv///nAv/////yP4AAAAAC/////lAH/////wAAAAAI8wAAAACPMv/////xCP///+UAL5AAAvkAAC+QAAL///Yv//9i+QAAL5AAAvkA",
"AC+QAAL5AAAP//9gbv/2L5AAAH9C+QAAB/QvkAAAf0L5AAAH9C+QAAB/QvkAAAf0L5AAAH9A//////IG7///9wBvkAAAAO4QzzAAAI9wA/sAAC/QAAr0AAr0AAAv0AP7AAAAj2DPIAAAAO5vkAAAAAb/8QAAAAAN",
"9wAAAD+QAAr8AAB/YN8QAf/0AA3wBvcAj8+wBPkAH9AP8d8wrzAAn0f5Bvsf0AAD+98gDvn3AAAM/7AAf/8QAABv9AAB/6AAAAD9AAAI9AAAHvMAA/8gP+IB70AAT9HPUAAAb/9wAAAAz9AAAACP75AAAF/Av2AA",
"P+EB30Ae8wAC/yBfYAAAnxX2AAAJ8V9gAACfFfYAAAnxX2AAAJ8V9gAACfFfcAAArxP/////8Qj/////EAAAAAnxAAAAAK8QC/////AAv///5QAv/////0L/////9AAAAAr3AAAAPdMAAAB/kAAAAs5QAAAF/BAA",
"AAL/////9C//////QAPdAM+gDsAA7AAfwArkAJ9gAPwADsAA7AAM+gA90C+S+S+S+S+S+S+S+S+S+S+S+S+S+S+QP6AC32AC+AAvkAL7AAj0AL8wL5AC+QAvgC32A/oAj8YSAQOv4AAAAAAAAAAAAAAAAAAAAAAN",
"0AAAAAAfoAAAAABPYAAAAAAAAAAAAAAAAAAAL////+cAL/////8gAAAAAH9AL/////9AL/////9AL5AAAH9AL5AAAH9AD/////9ABe////9AAACPIAAAAAzwAAAAAPsAAAAAAAAAAAAAAAAAAG7///5wH/////8j",
"+QAAB/Q//////0P/////9D+AAAAAA/kAAAAAH/////9Abv////QL8A7QH5AAAAAAL5AvkC+QL5AvkC+QL5AvkC+QAAAfkAAAAAX2AAAAAI8gAAAAAAAAAAAAAAAAAG7///5wH/////8j+QAACPM/gAAAf0P4AAAH",
"9D+AAAB/Q/kAAAfzH/////8gbv///nAAAB+gAAAABPYAAAAAjzAAAAAAAAAAAAAAAAAC+QAAB/QvkAAAf0L5AAAH9C+QAAB/QvkAAAf0L5AAAH9C+QAAB/QP/////yBu////cAAAAPwAAAAAAC+AAAAAAAb1AAAA",
"AAAAAAAABO/////5AO//////9B+wAAAAX3H6AAAABPcfoAAAAE9x+gAAAAT3H///////cf//////9x+gAAAAT3H6AAAABPcfoAAAAE9x+gAAAAT3AAAI8wAAAAAL8AAAAAAOwAAAAAAAAAAAH//////3H//////3",
"H6AAAAAAH6AAAAAAH6AAAAAAH/////wAH/////wAH6AAAAAAH6AAAAAAH6AAAAAAH//////3H//////3DtAfkF9gAAAfoB+gH6AfoB+gH6AfoB+gH6AfoB+gH6AAAAD7AAAAAAA/cAAAAAAH9AAAAAAAAAAAAAXv",
"////+AD///////MvoAAAAG9i+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+gAAAAb2D///////MF7/////gAAAAPsAAAAAAD9wAAAAAAf0AAAAAAAAAAAAL5AAAABfYvkAAAAF9i+QAAAA",
"X2L5AAAABfYvkAAAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L6AAAABvYP//////8wXv////+AAB7pMCAAAAFt9gAAAAAAAAAAAAAAAC/////3Av/////yL6AAAH9C+QAABvQvkAAAb0L5AAAG9C+QAABv",
"QvkAAAb0L5AAAG9AAAL+kgEAAAAAF99gAAAAAAAAAAH/UAAABfYf/zAAAF9h/f4QAAX2H6f7AABfYfoK+QAF9h+gDfYAX2H6AC7zBfYfoABP4V9h+gAAf8X2H6AAAK/fYfoAAADP9h+gAAAB72AACvH8AAAArx/A",
"AAAAAAAAAAAAAAAAL5AAAH9C+QAAB/QvkAAAf0L5AAAH9C+QAAB/QvkAAAf0L5AAAH9A//////IG7///9wAAAJ8u0AAAAAny7QAAAAAAAAAAAvkAAAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L5AAAABf",
"YvkAAAAF9i+QAAAAX2L5AAAABfYvoAAAAG9g///////zBe/////4AAAAAC+QAAAAAvkAAAAAAAAAAAAAAAAAAAAvkAHP///3AJ////sAC/AAAAAAvwAAAAAL8AAAAACf/////1HP////9S+S+QAAUi+S+S+S+S+S",
"+S+S+Qbv5wHyAvJPIB9E8gH0HyAvIG7/cAAAAAAAAAAAAAAAAAAAAAAAAAAAAC+U929S+U929S//////cv/////3AAAAAAAAAAAAAAAAAAAAAAAAAAAAAC///////0L///////QAAAAAAAAAAAAAAAAAAAAAAAAA",
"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",
"AA/TAP/gAN8QDfEA3xAN8QDfEA3xAN8QDfEA3xD/4A/TAAAJ9gAAAJ9gAC+r+r4G////8wKf/4EAC//5AAb+P/MACkB4AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAB/QAAAf0AAAH9AAv///+L////gAH9AAAB/Q",
"AAAAAAAAAAAAD+D+D8DCD////0D////0AAAAAAAAAAAAAAAAAAAAAAAAD+AP4AAAAABkAAAABPQAAAAu8gAAAN9AAAAL9wAAAJ+QAAAG/AAAAE/RAAAC7yAAAA30AAAAv3AAAADpAAAAAKAAAAAAAs//////wgDP",
"///////AD/AAAABO/wD/AAAAb//wD/AAAJ/2/wD/AAG/5A/wD/AC39IA/wD/BO+xAA/wD/b/kAAA/wD//2AAAA/wD/9AAAAA/wDP///////AAs//////wgAAC/8ACf/wBv//BP9P8FZA/wAAD/AAAP8AAA/wAAD/",
"AAAP8AAA/wAAD/AAAP8AAs//////wgDP//////+wD/AAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAs//////+wDP//////wgD/AAAAAAAAD/AAAAAAAAD/AAAAAAAAD////////wD////////wADz/////5g",
"AN///////yAP4AAAAAn1AAAAAAAAn2AAAAAAAAn2AAC//////0AAC//////3AAAAAAAAH9AAAAAAAAD+AAAAAAAAD+AP4AAAAAH+AN///////6ADz//////BAAAAAAHPoAAAAAHf+gAAAALf/6AAAALv6foAAAPv",
"0l+gAAT/wQX6AAX/oABfoAb/gAAF+gDv//////+O///////4AAAAAF+gAAAAAAX6AAAAAABfoAAP////////AP////////AP8AAAAAAAAP8AAAAAAAAP8AAAAAAAAP///////CAP///////7AAAAAAAAD/AAAAAA",
"AAD/AAAAAAAAD/AP8AAAAAD/AM///////7ACz//////CAALP/////QAAz//////QAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA///////8IA////////sA/wAAAAAP8A/wAAAAAP8A/wAAAAAP8A/wAAAAAP8Az///",
"////sALP/////8IA//////sQ//////+gAAAAAC/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAs//////wgDP///////AD/AAAAAA/wD/AAAAAA/w",
"D/AAAAAA/wDf///////gCv//////+gDvAAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wDP///////AAs//////wgAD3/////+xAN///////6AP4AAAAAH9Af0AAAAAH+Af0AAAAAH+AP4AAAAAH+AN///////+",
"ADz//////+AAAAAAAAH+AAAAAAAAH+AAAAAAAAH9AN///////6AD3/////+xAA/gD+AAAAAAAAAAAAAAAAAAAA/gD+Af0f0AAAAAAAAAAAADMf0f0focEAAAAGYAAAPPcAAZ/+MAbv+AAL/8IAAO+wAAAL/8IAAA",
"Xv+AAAAZ/+MAAAPPcAAAAGYAD/////9g//////YAAAAAAAD/////9g//////YAAAAAAAAAAAAAAAAAAAAAAKIAAAAP+AAAAJ/+UAAAPP+yAAAG//QAAAP/cAAH//QAPf+yAJ/+QAAP+AAAAKIAAAAH//////sX//",
"////+QAAAAAC/QAAAAAB/QAAAAAB/QAAAAAC/QAI7///+QBf////sQB/cAAAAAAAAAAAAAAAAAAAAACPcAAAAACPcAAAAALP/////8IAz///////sA/wAAAAAP8A/wCf/5AP8A/wX///YP8A/wnwAPkP8A/wrwAO",
"oP8A/wnwAOoP8A/wX/////8A/wCf////8A/wAAAAAAAAz///////8ALP//////8AAs//////wgC////////AD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD////////wD////////wD/AAAAAA/wD/AAAA",
"AA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wAP//////5wAP///////0AP8AAAAAj3AP8AAAAAf3AP8AAAAAj3AP///////1AP///////5AP8AAAAAD/AP8AAAAADvAP8AAAAADvAP8AAAAAD/AP///////8AP////",
"///CAALP//////8Az///////8A/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAAz///////8ALP//////8AD///////wgD////////AD/AA",
"AAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD////////AD///////wgAP///////gD///////4A/wAAAAAAAP8AAAAAAAD/AAAAAAAA/wAAAA",
"AAAP//////AAD//////wAA/wAAAAAAAP8AAAAAAAD/AAAAAAAA///////+AP///////gD///////4P///////g/wAAAAAAD/AAAAAAAP8AAAAAAA/wAAAAAAD//////wAP//////AA/wAAAAAAD/AAAAAAAP8AAA",
"AAAA/wAAAAAAD/AAAAAAAALP/////8IAz///////wA/wAAAAAP8A/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAP//8A/wAAAP//8A/wAAAAAP8A/wAAAAAP8A/wAAAAAP8Az///////wALP/////8IAD/AAAAAA",
"r0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D////////0D////////0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0AP8A/wD/AP8A/wD/AP8A/wD/AP8A/wD/AP8AAA",
"AAAADvAAAAAAAA7wAAAAAAAO8AAAAAAADvAAAAAAAA7wAAAAAAAO8AAAAAAADvAAAAAAAA7wAAAAAAAO8O8AAAAADvDvEAAAAA7wr///////wBv//////CAP8AAAAD/0D/AAAAHvcA/wAAAL+gAP8AAAj8AAD/AA",
"BP4QAA/wAB7yAAAP////gAAAD/////IAAA/wAB3+EAAP8AAC78AAD/AAAC76AA/wAAAD/3AP8AAAAE/0D/AAAAAAAA/wAAAAAAAP8AAAAAAAD/AAAAAAAA/wAAAAAAAP8AAAAAAAD/AAAAAAAA/wAAAAAAAP8AAA",
"AAAAD/AAAAAAAA/wAAAAAAAP////////D////////w/7AAAAAC77AP/5AAAADf+wD//2AAAL/vsA/0/0AAj+X7AP8H/yBv80+wD/AJ/V/1BPsA/wAL//cAT7AP8AAd+gAE+wD/AAArAABPsA/wAAAAAAT7AP8AAA",
"AAAE+wD/AAAAAABPsA/wAAAAAAT7AA/7AAAAAP8A//kAAAAP8A//9gAAAP8A/0/0AAAP8A/wf+IAAP8A/wCf0QAP8A/wAM+wAP8A/wAB35AP8A/wAAL/YP8A/wAABP9P8A/wAAAG//8A/wAAAAn/8A/wAAAAC/8A",
"As//////wgDf//////+wD/AAAAAB/gD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD/AAAAAA/gDf//////+wAs//////wgAP///////CD////////A/wAAAAAP8P",
"8AAAAAD/D/AAAAAA/w/wAAAAAP8P///////8D///////wg/wAAAAAAAP8AAAAAAAD/AAAAAAAA/wAAAAAAAP8AAAAAAAAs//////wgAN///////7AA/wAAAAAf4AD+AAAAAA/wAP4AAAAAD/AA/gAAAAAP8AD+AA",
"AAAA/wAP4AAAAAD/AA/gAAAAAP8AD+AAAAAA/wAP8AAAAAD+AA3////////4As////////gP///////CAP///////8AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP///////8AP///////CAP8AAAz6AA",
"AP8AAALvcAAP8AAABP9AAP8AAAAI/hAP8AAAAAv8AAPP/////7EA3///////oA/gAAAAAf0B/QAAAAAAAB/QAAAAAAAA/gAAAAAAAA3//////7EALP//////sAAAAAAAAf0AAAAAAAAf4B/gAAAAAf0A7///////",
"sAPf/////7EAr///////9a////////UAAAL9AAAAAAAC/QAAAAAAAv0AAAAAAAL9AAAAAAAC/QAAAAAAAv0AAAAAAAL9AAAAAAAC/QAAAAAAAv0AAAAAAAL9AAAAAAAC/QAAAA/gAAAAAP8A/gAAAAAP8A/gAAAA",
"AP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/wAAAAAP4A3///////sALP/////8IAH/IAAAAAAB7zCPsAAAAAAJ+gAO9QAAAAAv8gAF/QAAAAC/gAAAz3AAAA",
"T+AAAAP/EAAA31AAAACvkAAH/AAAAAAf8wAe8wAAAAAH/ACfoAAAAAAA31L/EAAAAAAAX+z3AAAAAAAAC//gAAAAAAAAAv9QAAAAP+AAAAn9AAAAr2DfMAAA7/IAAA/xB/kAAF//gAAG+gAf8AAL+P4AAM9QAL9Q",
"Af8M9AAf4AAG+wBvoG+gB/kAAA/xDPQB/wDfMAAAr2L+AAv1P9AAAAT8j5AAX7n4AAAADv7zAAD/7yAAAACf/QAACf/AAAAAA/9wAABP9gAAAAAN8QAAAO8QAAAe+AAAAB34AD/2AAAM+wAAX/QACf0QAAB/4gf+",
"IAAAAK/V/0AAAAAAz/9gAAAAAAL/wAAAAAAAz/9gAAAAAK/V/0AAAAB/4gf+IAAAX/QACf0QAD/2AAAM+wAe+AAAAB34AF/hAAAACPwAn8AAAAT/IADfkAAC71AAAv9QAN+QAAAG/yCv0AAAAAr9j/IAAAAADf/2",
"AAAAAAA/+gAAAAAAAL8wAAAAAAAL8wAAAAAAAL8wAAAAAAAL8wAAAAAAAL8wAAAAH////////gH////////gAAAAAABf+QAAAAAAj/cAAAAAAK/0AAAAAAHP4gAAAAAD78EAAAAABP+gAAAAAAf/cAAAAAAJ/1AA",
"AAAADP4wAAAAAAH////////gH////////gAP/xD/8Q/gAP4AD+AA/gAP4AD+AA/gAP4AD+AA//EP/xCgAAAAAOkAAAAAv3AAAAAd9AAAAALvIAAAAE/RAAAABvwAAAAAn5AAAAAL9wAAAAHfQAAAAC7yAAAABPQA",
"AAAAZB//Af/wAP8AD/AA/wAP8AD/AA/wAP8AD/AA/wH/8B//AA////////8A////////8E+gH9AN8QAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAB//////kB//////9QAAAAAG+AAAAAAG+R//////+R//",
"////+R/gAAAG+Q/gAAAG+Q3/////+QPf////+Q/gAAAAAA/gAAAAAA/gAAAAAA/gAAAAAA//////kA//////9g/wAAAG+Q/gAAAF+Q/gAAAF+Q/gAAAF+Q/gAAAF+Q/wAAAG+Q//////9g//////kAPf////+ADv",
"/////4Af4AAAAAAB/QAAAAAAH9AAAAAAAf0AAAAAAB/QAAAAAAH+AAAAAAAO//////gAPf////+AAAAAAA7wAAAAAA7wAAAAAA7wAAAAAA7wCf/////wb//////wn2AAAA7wn1AAAA7wn1AAAA7wn1AAAA7wn1AA",
"AA7wn2AAAA7wb//////wCf/////wA9////6ADv/////1H+AAAAf4H9AAAAb4H//////4H//////4H9AAAAAAH+AAAAAADv/////4A9/////4A8//8w3///MP4AAAD+AAAA////MP///zD+AAAA/gAAAP4AAAD+AA",
"AA/gAAAP4AAAD+AAAA/gAAAF7////mAf//////JPsAAACvVPsAAACfVPsAAACfVPsAAACfVPsAAACfVPsAAACvUf//////UF7/////UAAAAACfUAAAAACvUAb/////IAb////mAP4AAAAAAP4AAAAAAP4AAAAAAP",
"4AAAAAAP/////5AP//////YP8AAABvkP4AAABfkP4AAABfkP4AAABfkP4AAABfkP4AAABfkP4AAABfkP4AAABfkf4B/gAAAHYB/gH+Af4B/gH+Af4B/gH+Af4B/gAAAI9wAACPcAAAAAAAAElAAACPcAAAj3AAAI",
"9wAACPcAAAj3AAAI9wAACPcAAAj3AAAI9wAACPcAAAj3AAAI9l////Nf//5wD+AAAAAAD+AAAAAAD+AAAAAAD+AAAANBD+AAAI/iD+AAB/4gD+AAb/MAD+AE/0AAD///9gAAD///+AAAD+AE/3AAD+AAT/YAD+AA",
"Bf9QD+AAAF/zH+AAH+AAH+AAH+AAH+AAH+AAH+AAH+AAH+AAH+AAH+AAD+AADf/zA9/zD/////////oAD/////////9wD/AAA/0AAF+gD+AAAvwAAE+gD+AAAvwAAE+gD+AAAvwAAE+gD+AAAvwAAE+gD+AAAvwA",
"AE+gD+AAAvwAAE+gD+AAAvwAAE+gD/////+QAP//////YA/wAAAG+QD+AAAAX5AP4AAABfkA/gAAAF+QD+AAAAX5AP4AAABfkA/gAAAF+QD+AAAAX5AD3////oAO//////Uf4AAAB/gf0AAABvgf0AAABvgf0AAA",
"Bvgf0AAABvgf4AAAB/gO//////UD3////4AP/////5AP//////YP8AAABvkP4AAABfkP4AAABfkP4AAABfkP4AAABfkP8AAABvkP//////YP/////5AP4AAAAAAP4AAAAAAP4AAAAAAP4AAAAAAK//////B/////",
"//CvUAAAD/CvQAAAD/CvQAAAD/CvQAAAD/CvQAAAD/CvUAAAD/B///////AK//////AAAAAAD/AAAAAAD/AAAAAAD/AAAAAAD/AD3///8Q7////xD+AAAAAf4AAAAB/gAAAAH+AAAAAf4AAAAB/gAAAAH+AAAAAf",
"4AAAAATf///+cA7/////8y/QAAAI9y/QAAAAAA7////+gATf////9AAAAAAH9x/QAAAH9w7/////9APf///+gA/gAAAP4AAAD+AAAA/gAAAP///zD///8w/gAAAP4AAAD+AAAA/gAAAP4AAAD+AAAA3///MD3//z",
"D+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AP4AAABvkA3/////9gA9////+QBf0AAAAAr4DPcAAAA/4AP/EAAAz2AAn5AABv0AAB/zAA7zAAAH+wCPoAAAAN9S/yAAAABP2vgA",
"AAAAC//gAAAAAAL/UAAAL+AAAL/gAACfcM9QAC//cAAP8QX8AAn+/gAG+gAO8wH/PvYA30AAj5CPwH/gP9AAAv8e9QDvafcAAAv9/QAI/f8QAABP/2AAH/+wAAAA3+AAAJ/0AAAAB/gAAAH+AAAN+AAALvYC72AB",
"34AAP/QM+gAABP+/sAAAAG/8AAAAAI/+EAAABv6fwAAAT/ML+wAC/1AA35Ae+AAALvZPsAAACfZPsAAACfZPsAAACfZPsAAACfZPsAAACfZPsAAACfZPsAAACfY/sAAACfYf//////YF7/////YAAAAACfYAAAAA",
"CfUAb/////IAb////mAP//////kA//////+QAAAAAK/jAAAAA9+xAAAAB/9gAAAAG/0gAAAATvkAAAAAj+UAAAAAD//////5AP//////kAG/QJ/0DPIAzyAM8gf9EJ8wBf8QDPIAzyAM8gCf9AG/QA/gD+AP4A/g",
"D+AP4A/gD+AP4A/gD+AP4A/gD+AP4A/gD+AfwgH/wAD/AA/wAP8AC/oAHtAN9wD/AA/wAP8B/8AfwgB/6TAhAn36AAAAAAAAAAAAAAAAAAAAAAP7AAAAAAB/cAAAAAAL8wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAf",
"/////5AB//////9QAAAAAAb4AAAAAABvkB//////+QH//////5Af4AAABvkA/gAAAG+QDf/////5AD3/////kAAAD/AAAAAAP7AAAAAAf3AAAAAAAAAAAAAAAAAAAAAAAAAAAAPf///+gA7/////9R/gAAAH+B/Q",
"AAAG+B//////+B//////+B/QAAAAAB/gAAAAAA7/////+APf////+Aj2DPIP4AAAAAAAAB/gH+Af4B/gH+Af4B/gH+Af4B/gAAAI9wAAAAAM8wAAAAAP8AAAAAAAAAAAAAAAAAAAAAAAAAAAA9////6ADv/////1",
"H+AAAAf4H9AAAAb4H9AAAAb4H9AAAAb4H9AAAAb4H+AAAAf4Dv/////1A9////+AAAAH9wAAAAAAvzAAAAAAD/AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAD+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AP4AAABvkA",
"/gAAAG+QD+AAAAb5AP4AAABvkA3/////9gA9////+QAAAAA/sAAAAAAAB/cAAAAAAAC/MAAAAAAAAAAAAAAAAAAAAAAAACz//////CAL///////8AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP//////",
"//AP////////AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AAAADfEAAAAAAB/QAAAAAABfkAAAAAAAAAAAAAAAAAAAAAAA///////+AP///////gD/AAAAAAAA/wAAAAAAAP8AAAAAAAD/AA",
"AAAAAA//////8AAP//////AAD/AAAAAAAA/wAAAAAAAP8AAAAAAAD///////4A///////+AM8w/gP7AAAAAAD/AP8A/wD/AP8A/wD/AP8A/wD/AP8A/wD/AAAABPoAAAAAAACPYAAAAAAADPIAAAAAAAAAAAAAAA",
"AAAAAAAAACz//////CAN///////7AP8AAAAAH+AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP8AAAAAD+AN///////7ACz//////CAAAABPoAAAAAAACPYAAAAA",
"AADPIAAAAAAAAAAAAAAAAAAAAAAAAP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP8AAAAAD+AN///////7ACz//////CAA",
"C/1yAgAAABAo73AAAAAAAAAAAAAAAAAAAAAAAAAAAAD/////+QAP//////YA/wAAAG+QD+AAAAX5AP4AAABfkA/gAAAF+QD+AAAAX5AP4AAABfkA/gAAAF+QD+AAAAX5AAAAn9ggIAAAAAECjfgAAAAAAAAAAAAA",
"AAAAAAAAAA/7AAAAAP8A//kAAAAP8A//9gAAAP8A/0/0AAAP8A/wf+IAAP8A/wCf0QAP8A/wAM+wAP8A/wAB35AP8A/wAAL/YP8A/wAABP9P8A/wAAAG//8A/wAAAAn/8A/wAAAAC/8AAAT7P7AAAABPs/sAAAAA",
"AAAAAAAAAAAAAAAAAAAAAAAA/gAAAG+QD+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AN//////YAPf////kAAAAA/g/wAAAAAA/g/wAAAAAAAAAAAAAAAAAAAAAAAP4AAAAAD/",
"AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP8AAAAAD+AN///////7ACz//////CAAAAAAT7AAAAAAT7AAAAAAAAAAAAAAAAAAAAAAT6",
"AAn////4AH////+hAK9QAAAAAK9AAAAAAK9AAAAAAK9QAAAAAH//////+gr/////+g/gD+AAAAVQD+AP4A/gD+AP4A/gD+AP4A/gBN/9MA///+AvYAjxL2AI8Q///+AE3/0wAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
"AAAAAAAAAA/g3yn1D+DfKfUP//////wA///////AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAP///////9AP///////9AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAACP/////4AF//////+ACPYAAA",
"AAAAn2AAAAAAb//////5AG//////+QAAn2AAAAAAb//////5AG//////+QAAn2AAAAAAAI9gAAAAAABf//////gACf/////4BA4CAMQAAABYAA8A8w8NAAAAAE8ADwDzDw1iAAAAL/wAAABP+wB/+wAALv4gAJ/4",
"AB3/MAAAz/YL/1AAAAHf+/+AAAAAAv//sAAAAAAH//EAAAAAAv//sAAAAAHf+/+AAAAAv/YL/1AAAJ/4AB3/MAB/+gAALv4gH/wAAABP+wACv/////+xAM///////6AP9QAAAAf+AP9QAAAAf/AP9QAAAAf/AP9Q",
"AAAAf/AP9QAAAAf/AP9QAAAAf/AP9QAAAAf/AP9QAAAAf/AP9QAAAAf+AM///////6ACz/////+xAAQNeQALEgAAIAAEAAAEAAAAAAAhAAMA9gMLAAAAACIABQD2BQoRAAAAIwAJAPYJCioAAAAkAAgA9QgNVwAA",
"ACUACwD2CwuLAAAAJgAJAPYJC8gAAAAnAAMA9gMK+gAAACgABAD2BA0JAQAAKQAEAPYEDSMBAAAqAAUA9gUKPQEAACsACAD4CAhWAQAALAADAP4DBHYBAAAtAAUA+wUFfAEAAC4AAwD+AwOJAQAALwAF//UHDY4B",
"AAAwAAkA9gkLvAEAADEABQD2BQruAQAAMgAHAPYICgcCAAAzAAcA9gcLLwIAADQACQD2CQpWAgAANQAHAPYIC4MCAAA2AAgA9ggLrwIAADcACAD2CArbAgAAOAAIAPYICwMDAAA5AAgA9ggLLwMAADoAAwD5Awhb",
"AwAAOwADAPkDCWcDAAA8AAgA+AgIdQMAAD0ACAD5CAeVAwAAPgAIAPgICLEDAAA/AAcA9gcL0QMAAEAADQD2DQ34AwAAQQAK//YLCk0EAABCAAoA9goKhAQAAEMACQD2CQu2BAAARAALAPYLCugEAABFAAkA9gkK",
"HwUAAEYACAD2CApMBQAARwAKAPYKC3QFAABIAAsA9gsKqwUAAEkABAD2BAriBQAASgAH//YIC/YFAABLAAkA9goKIgYAAEwACAD2CApUBgAATQAMAPYMCnwGAABOAAsA9gsKuAYAAE8ACwD2CwvvBgAAUAAJAPYJ",
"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",
NULL };
static const char *const hr_sky_b64[] = {
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQgWBQgXBQgXBQgXBQgXBQkXBQkXBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkXBQkXBQgXBQgXBQgXBQgXBQgXBQgWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQgWBQgXBQgXBQgXBQgXBQkXBQkYBQkYBQoYBQoYBQoZBQoZBQoZBQsZBQsZBQsZBQsZBQsZBQsZBQoZBQoZBQoZBQoYBQoYBQkYBQkYBQkYBQkXBQgXBQgXBQgXBQgXBQgWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQgWBQgXBQgXBQgXBQkXBQkYBQkYBQoYBQoZBQsZBQsZBQsaBQwaBQwaBQwaBQ0bBQ0bBQ0bBQ0bBQ0bBQ0bBQwaBQwaBQwaBQwaBQsZBQsZBQoZBQoYBQoYBQkYBQkYBQkXBQgXBQgXBQgXBQgXBQgW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQgXBQgYBQgYBQgYBQkYBQkZBQoZBQoaBQsaBQsaBQwbBQwbBQ0cBQ4cBQ4dBQ4dBQ8eBg8eBg8eBg8eBg8eBg8eBg8eBQ8eBQ4dBQ4dBQ4dBQ0cBQ0cBQwbBQwbBQsaBQsaBQoaBQoZBQkZBQkZBQkYBQgYBQgY",
"BQgYBQgYBQgXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQgY",
"BQgYBQgYBQkZBQkZBQoZBQoaBQsaBQsbBQwcBQ0cBg4dBg8eBg8eBhAfBhAfBhEfBhIgBhIgBhIgBhIgBhIgBhIgBhIgBhIgBhEgBhEfBhAfBhAeBg8eBQ4dBQ4dBQ0cBQwbBQwbBQsaBQsaBQoaBQoZBQkZBQkZ",
"BQkYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgXBQgXBQgXBQgXBQgXBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgXBQgXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcYBQcYBQgYBQgY",
"BQgZBQkZBQkZBQoaBQsbBgsbBgwcBg0dBg4eBg8eBhAfBhEgBhIhBhMhBhQiBhQjBhUjBhUjBhYkBhYkBhYkBhYkBhUjBhUjBhUjBhQiBhMiBhMhBhIgBhEgBhAfBhAeBQ8eBQ4dBQ0cBQ0cBQwbBQsaBQsaBQoa",
"BQoZBQkZBQkZBQkZBQkYBQkYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgXBQcXBQcXBQcXBQcX",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgY",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgZBQgZBQgZBQkZBQkaBQka",
"BgobBgobBgscBgwdBg0dBg4eBg8fBhAgBhEhBhIiBhQjBhUkBhYlBxcmBxgmBxknBxonBxooBxsoBxsoBxsoBxsoBxooBxooBhonBhgmBhgmBhclBhYkBhUkBhQjBhMiBhIhBhEgBhAfBQ8fBQ8eBQ4dBQ0dBQwc",
"BQwcBQsbBQsbBQsbBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQsbBQsbBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQkaBQkZBQkZBQkZBQkZBQkZBQkZBQgZBQgY",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgY",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgZBQgZBQgZBQgZBgkaBgkaBgkaBgobBgob",
"BgscBgwdBgweBg4fBw8gBxAhBxEiBxMjBxUkBxYlBxcmBxknBxopBxwpBx0rBx4rBx8sBx8sByAtByAtByAtByAtByAsBx8sBx8rBx4rBx0qBxwpBhsoBhknBhgmBhclBhYkBhUjBhQiBhMhBhIgBhEfBRAfBQ8e",
"BQ8dBQ4dBQ0cBQ0cBQ0cBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwcBQ0cBQ0cBQ0cBQ0cBQ0cBQ0cBQ0cBQ0cBQ0cBQwcBQwbBQwbBQwbBQsbBQsbBQsaBQsaBQoaBQoaBQoZBQoZBQkZBQkZ",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgY",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgZBQgZBQgZBggZBggaBgkaBgkaBgkbBgkbBgocBgocBwsd",
"BwweBw0fBw4gBxAhBxEiBxIkCBQlCBYmCBcoCBkpCBsrCB0sCB4tCCAuCCEvCCMwCCQwCCUxCCUxCCYyCCYyCCYxCCUxCCUwByQwByMvByIuByEtByAsBx4rBx0qBxwoBhonBhkmBhclBhYkBhUjBhQiBhMhBhIg",
"BhEgBhAfBRAfBQ8eBQ8eBQ8dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ8dBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ4dBQ4dBQ4dBQ0cBQ0cBQ0cBQwbBQwbBQsbBQsaBQsaBQoaBQoa",
"BQkaBQkaBQkaBQkaBQkZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZ",
"BQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgaBQgaBQgaBggaBggbBggbBgkbBgkcBgkcBwkdBwodBwoeBwsfBwsgCAwh",
"CA0iCA8jCBAkCBElCBMnCRUoCRcqCRkrCRstCR0uCR8wCSExCSMzCSU0CSc1CSg2CSk3CSo3CSs4CSs4CCs4CCs4CCs3CCs3CCo2CCk1CCg0CCYzByUyByMwByIvByAuBx8sBx0rBxwqBhooBhknBhcmBhYlBhUk",
"BhQjBhQjBhMiBhIhBhEhBhEhBhEgBhEgBhAgBhAgBhAgBhAgBhAgBhEgBhEgBhEhBhEhBhEhBhEhBhIhBhIhBhIhBhIhBhIhBhIhBhEhBhEhBhEhBhEgBhAgBRAgBQ8fBQ8fBQ4eBQ4eBQ0dBQ0dBQwcBQwcBQsc",
"BQoaBQoaBQkaBQkaBQkaBQkaBQkaBQkZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZ",
"BQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgaBQgaBQgaBggaBggbBggbBggbBgkcBgkcBwkcBwkdBwoeBwofCAofCAsgCAwhCAwiCQ4j",
"CQ8lCRAmCRInChQpChYrChgsChouChwwCx8yCyEzCyM1CyY3Cyg4Cio6Ciw7Ci48Ci88CjA9CjE9CTI+CTI9CTI9CTE9CTE8CTA7CS86CC45CCw4CCs3CCk1CCg0CCYyByQxByIvByEuBx8sBx0rBxwqBhspBhkn",
"BhgnBhcmBhYlBhUlBhUkBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhQjBhQjBhMiBhMiBhIhBhEhBhEgBRAgBQ8fBQ8fBQ4eBQ4eBQ0d",
"BgsbBgsbBgobBgobBgobBgoaBgkaBgkaBgkaBgkaBgkZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggaBggaBggaBggaBggaBggaBggaBggaBggaBgga",
"BggaBggaBggaBggaBggaBggaBggaBggaBggaBggaBggaBggZBggZBggZBggZBggZBggaBggaBggaBggaBggaBggaBggaBwgbBwgbBwgbBwkcBwkcBwkcCAkdCAkeCAoeCQofCQogCQshCgsiCgwjCg0kCw4lCw8n",
"DBEoDBIqDBQsDBYtDRgvDRsxDR0zDSA1DSI3DSU5DSg7DSo8DS0+DS8/DTFADDNCDDVCDDZDDDdDDDhEDDhDCzhDCzhDCjdCCjZBCjVACjQ/CjM9CTE8CS86CS05CSs3CSo2CSg0CCYyCCQxCCIvCCEuCB8tCB4s",
"CB0qBxspBxsoBxkoBxknBxgnBxgmBxcmBxcmBxcmBxcmBxcmBxcmBxgmBxgmBxgnBxgnBxknBxknBxknBxkoBxkoBxkoBxkoBxknBxknBxgnBxgmBxcmBxcmBxYlBxUkBxQkBxQjBxMiBxIhBxEhBhEgBhAgBhAg",
"BgwdBgwdBgwdBgsdBgscBgscBgocBgocBgobBgkbBgkbBgkbBgkbBgkaBggaBggaBggaBggaBggaBggbBggbBggbBggbBggbBggbBggbBgkbBgkbBgkbBgkbBgkbBgkbBgkbBgkbBgkcBwkcBwgcBwgcBwgcBwgc",
"BwgcBwgcBwgcBwgcBwgcBwgcBwgbBwgbBwgbBwgbBwgbBwgbBggbBggbBggbBggbBwgbBwgbBwgbBwgcBwgcBwgcBwkcBwkdBwkdCAkdCAkeCAkfCQkfCQogCQohCgoiCgsjCwskCwwlDAwmDA4nDQ8pDRAqDREs",
"DhMuDhQvDhYxDxkzDxs1Dx43DyA6DyM8DyY+DylADyxBDy9DDzJFDzRGDjZIDjlJDjpKDjxKDT1KDT5LDT5KDT5KDD5KDD5JDD1IDDxHCzpFCzlECjdCCjZBCjQ/CjI9CTA8CS46CSw4CSo3CSg1CSY0CCUyCCMx",
"CCIwCCAvCB8uCB4tCB4sCB0rCBwrCBwrCBwrCBwqCBwrCBwrCBwrCBwrCB0rCB0rCB0sCB4sCB4tCB4tCB4tCB4tCB4tCB4tCB4tCB4sCB0sCB0rCBwrCBsqBxopBxooBxgoBxcnBxYmBxUlBxUlBxQkBxMjBxMj",
"Bg8fBg8fBg4fBg4eBg0eBg0dBgwdBgwdBgscBgscBgscBgobBgobBgobBgobBgobBgobBgobBgobBgobBgobBgobBgocBgocBgocBgocBgocBgocBgocBgocBwocBwocBwocBwodBwodBwodBwodBwodBwodBwod",
"BwodBwodBwodBwodBwodBwodBwodBwodBwocBwocBwocBwkcBwkcBwkcBwkcBwkcBwkcBwocBwodBwodBwodCAodCAoeCAoeCAofCQofCQsgCQshCgsiCgsjCwwkCwwlDA0mDQ0nDQ4pDg8qDhArDxEtDxIvEBQx",
"EBYzERc1ERo3ERw5Eh87EiI9EiVAEihCEitEEi5GEjFIETRKETdLETpNEDxOED9PEEFQD0JQD0NRDkVRDkVRDkVQDUVQDUVPDURODENMDEJLDEBKDD9ICz1HCztFCjlDCjdBCjU/CjM+CTE8CS86CS05CSs3CSo2",
"CSg0CSczCCYyCCUyCCQxCCMwCCIwCCIvCCIvCCIvCCIvCCIvCCIvCCIvCCMwCCMwCCMwCCQxCCQxCCQxCCUxCCUyCCUyCCUxCCQxCCQxCCMwCCMwCCIvCCEuCCAuCB8tCB4rCB0rBxwpBxooBxkoBxgnBxcmBxcm",
"BxIhBxEhBhEhBhAgBhAgBg8fBg4eBg0eBg0dBgwdBgwdBgscBgscBgscBgscBgocBgocBgocBgocBgocBgocBgscBgsdBgsdBgsdBgsdBgsdBwsdBwseBwseBwseBwseBwseBwseBwseCAseCAsfCAsfCAsfCAof",
"CAofCAofCAofCAofCAofCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAofCQofCQogCQshCQshCgsiCgsjCwwkCwwlDAwmDQ0nDQ0oDg4qDw8rDw8tEBAvEREwEhIyEhQ0ExY2",
"Exg4FBo7FBw9FB8/FCJBFSREFShGFStIFS5LFDJMFDVPFDhQEztSEz5TE0FVEkNWEkVWEUdXEUlXEEpXD0tXD0tWDktWDktVDkpTDUlSDUhRDUdQDEVODENMDEJKC0BJCz5HCztFCjlDCjdBCjVACjQ+CjI9CTA7",
"CS46CS04CSw3CSs3CSo2CSk1CSg1CSg0CSg0CSg0CSg0CSg0CSg0CSg0CSk1CSk1CSk1CSo2CSo2CSo2CSs3CSs3CSs3CSs3CSo2CSo2CSk1CSk1CSg0CSYzCCUyCCQxCCMwCCEvCCAuCB8tCB4sCB0rBxwqBxsp",
"BxUlBxQkBxQkBxMjBxIjBxEiBhAhBhAhBg8gBg4fBg0fBg0eBgweBgweBgweBgseBgseBgseBgseBgsfBgsfBgwfBgwfBgwgBwwgBwwgBwwgBwwgBwwhBwwhBwwhCAwhCAwhCAwiCAwiCAwiCAwiCQsiCQsiCQsi",
"CQsiCQsiCQsiCQsiCQsiCQsiCQsiCQshCQshCQshCQshCQohCQohCQohCQohCQohCQohCQshCQshCQsiCQsiCgsjCgsjCgskCwwlDAwmDAwnDQ0oDQ0pDg0rDw4sDw8uEA8vERAxEhEzExI1FBM3FBU5FRY7FRg9",
"FhpAFxxCFx9EGCFHGCRJGCdMGCtOGC5QGDFSGDVUFzhWFzxYFj9aFkJbFUVcFEddFEpeE0xeE05eEk9eEVBeEVBdEFBcD1BbD1BaDk9ZDk5YDU1WDUtUDUpTDEhRDEZPDERNDEJMC0BKCz5ICjxGCjpECjhDCjZC",
"CjVACjM/CjI+CTE9CTA8CS87CS87CS47CS46CS46CS46CS46CS47CS47CS87CS88CTA8CTA8CTA9CTE9CTE9CTE9CTE9CTE9CTE9CTA8CS88CS87CS46CSw5CSs4CSo3CSk2CSc0CCUzCCQyCCMxCCIwCCEvCCAu",
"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",
"CS06CSw5CSs4CSk3CSc2CCU1CCMzCCEyCB8xCB4wCBwvCBsuCBotCBgtCBgtCBctCBcuCBcuCBcvCBcwCBgxCRgxCRgyCRgzCRgzCRk0Chk0Chk1Cxk2DBk2DBk3DRg3DRg3Dhg4Dhg4Dxc5EBc5EBc5ERc5EhY6",
"EhY6EhU5ExU5ExQ5ExQ5ExQ4ExM4ExM4ExM3ExM3ExI2ExI2ExI2ExI2ExI2ExI2ExI2FBI3FBI3FBI4FRM5FRM6FhM8FxQ9GBQ/GRVBGhZCGxZFHBdHHRhJHhhMHxlOIRpRIhtTIxxWJB1YJh9bJyBdKCJgKCNi",
"KSVlKihnKippKixsKy9uKzJwKzVyKjh0Kjt1KT52KUJ3KEV5J0h5Jkt6JE56I1F6IlR6IFZ5H1l5Hlp4HFx3G152GV91GGB0F2ByFmFxFWFwFGFuE2FsEmBrEmBqEV9oEF5nD11lD1xkD1tiDlphDlhgDldeDlZd",
"DlVcDVRbDVNbDVJaDVFZDVFZDVBYDVBYDVBYDVBYDVBYDVBYDVBYDVBZDVFZDVFZDlFaDlJaDlJbDlJbDlNbDlNbDlNbDlNbDlJbDVJaDVFZDVBZDU9YDU5WDUxVDUtUDElSDEdRDEZPDERODENNC0FLC0BKCz9J",
"CjNBCjJACTA/CS89CS08CSs7CSg5CSY4CSQ2CCI1CCA0CB80CB4zCB0zCBwzCBs0CBs0CRs1CRs1CRs2CRs3CRw4CRw5Chw6Ch06Ch07Cx08DB08DB09DR0+DR0+Dhw+Dxw/Dxw/EBtAERtAEhtBExpBExpBFBlB",
"FBlBFRhBFRhBFRdBFhdBFhdAFhZAFhY/FhU/FhU+FhU+FhQ+FhQ9FhQ9FhQ9FhQ9FhQ+FxQ+FxQ/GBU/GBVBGRVCGRZDGhZFGxdHHBdJHRhLHhhNHxlPIRpSIhtUIxxXJB1ZJh5cJx9eKCBhKSFjKiJmKyRoLCVq",
"LSdtLilvLixxLi5zLjB1LjN3LjV5Ljh6Ljt8LT59LEJ+K0R/Kkh/KUp/KE5/JlB/JVN/JFV+Ilh+IFp9H1x8HV17HF95GmB4GWF3GGJ1FmJ0FWJyFGJxE2JvE2JuEmJtEWFrEWBqEF9pEF9nD15mD11lD1xkD1tj",
"DlpiDllhDlhhDlhgDldfDlZfDlZfDlZfDlVfDlVfDlVfDlZfDlZfDlZfDlZgDldgDldhDldhDlhhD1hhD1hiD1hiDlhiDlhhDlhhDldhDldgDlZfDlVeDlRdDlJcDVFaDU9ZDU5XDUxWDUpVDElTDEhSDEZRDEZQ",
"CzpGCzhFCzZECzVDCjJBCjBACi4+Cis9Cik8Cic7CiU6CiM5CiI5CiE4CiA5Ch85Ch86Ch86Ch87Ch88Ch89CyA+CyA/CyBADCFBDCFCDSFDDSFDDiFEDiFEDyFFECBGESBGEiBHEh9HEx9IFB5IFR5IFh1IFx1J",
"FxxJGBxJGBtIGRpIGRpIGRlHGRlHGRhGGRhGGRhFGRdFGRdEGRdEGhdEGhZEGhZEGhZEGhdFGxdGGxdHHBdIHRhJHRhKHhlMHxlOIBpQIRtSIhtUJBxXJR1ZJh1cJx5eKR9hKiBjKyFmLCJoLSNqLyRtLyZvMChx",
"MSl0Mit1Mi14Mi95MjF7MjN9MjZ+MjiAMTuBMT6CMEGCL0ODLkaDLUmDK0yDKk+DKVGCJ1SCJVaBJFiAIlp/IFx+H158HV97HGB5GmF4GWJ3GGN1F2N0FWNyFWNxFGNwE2NuEmJtEmJsEmFrEWFqEWBpEF9oEF9n",
"EF5nEF1mEF1lD1xlD1xkD1tkD1tkD1tkD1tkD1tkD1tkEFtkEFtkEFtlEFtlEFxmEFxmEFxmEF1mEF1nEF1nEF1nEF1nEF1nEF1mEFxmEFxlD1tlD1pkD1liD1hhD1dgD1VfDlRdDlJcDlFaDk9ZDk5YDU1XDUxW",
"DEBMDD5LDDxKDDtJCzhHCzZGCzNECzFDCy5CCyxACypACyg/Cyc/CyU/CyU/CyQ/CyRACyNBCyNCCyRDDCREDCRFDSVGDSVHDSVIDiZJDiZKDyZKDyZLECVMESVNEiVNEyVOFCROFCRPFSNPFiNPFyJQGSFQGSFQ",
"GiBQGx9QGx9QHB5QHB1PHR1PHRxOHRxOHRtNHRpNHRpMHRpMHRlMHhlLHhlLHhlMHhlMHhlNHxlNHxpOIBpPIBpRIRtSIhxUIxxWJB1YJR1aJh5cKB9eKR9hKiBjKyFmLCJoLiNqLyRtMCVvMSZxMid0Myh2NCl4",
"NSt6NSx8NS59Ni9/NjKANjOCNjaDNjiENTqFNT2GND+GM0KHMkSHMUeHL0qHLkyGLE+GK1GFKVSEJ1aDJViCJFqBIlx/IF19H198HWB7G2F5GmJ4GWJ2GGN1F2NzFmNyFWNxFGNwFGNvE2NuE2NtEmJsEmJsEmJr",
"EmFqEmFqEWBpEWBpEWBpEV9pEV9pEV9pEV9pEV9pEV9pEV9pEl9pEl9qEmBqEmBqEmBrEmFrEmFsEmFsEmFsEmFsEmFsEmFsEmFrEmFrEWBqEWBpEV9pEF5oEF1mEFtlEFpkD1liD1hhD1ZgD1VfD1ReDlNcDlJc",
"DUZTDURSDUNRDUFQDT5ODDxNDDlLDDZKDDRJCzJICy9HCy5GCyxGCytGDCpHDClHDChIDChJDShKDSlLDSlMDSlODipPDipQDipRDypSDytTECtTECtUESpVEipVEypWFClWFSlXFihXFyhYGCdYGSZZGiVZGyVZ",
"HCRZHSNZHiJZHiJYHyFYHyBYICBXIB9XIB5WIB5WIB1VIB1VIB1VIRxUIRxUIRxUIRxVIhxVIhxWIx1XIx1YJB1ZJR5bJR5dJh9fKCBgKSBiKiFlKyJnLCJpLSNrLyRuMCVwMSVyMiZ1Myd3NCh5NSl7Nip9Nit+",
"NyyAOC2COC+DODCEOTKGOTOHODWIODeJODmJNzyKNj6KNUCLNUOLNEWLMkeKMUqKL0yJLU+ILFGIKlOGKFWFJleEJVmDI1uBIVx/H15+Hl98HGB7G2F5GmJ4GWJ3GGN1F2N0FmNzFWNyFGRyFGRxFGRwE2RvE2Rv",
"E2NvE2NuE2NuEmNuEmNuEmNuEmNuEmNuEmNuEmNuEmNuEmNvE2NvE2NvE2NwE2RwE2RwE2RxE2RxE2RxE2VxE2VxE2VxE2VxE2RxEmRwEmRwEmNvEmNuEmJtEWFsEWBrEF9qEF1pEFxnEFtmD1plD1lkD1hjD1di",
"DkxZDktYDklXDUdWDURVDUJTDT9SDTxQDTpPDTdODTVODTNNDTFNDTBNDS9ODS5ODS5PDS1QDS5RDi5TDi5UDi5VDi9WDy9XDzBYEDBZEDBaETBbEjBcEzBdEy9dFC9eFS5eFi5fGC1fGS1gGixgGythHCphHSlh",
"HihhHyhhICdhISZgISVgIiRgIiNfIyNfIyJeIyJeIyFdJCFdJCBcJCBcJCBcJCBcJSBdJSBdJSBeJiBfJiBgJyFhKCFjKSJkKiJmKyNoLCNqLSRsLiVuLyZwMCZzMSd1Mih3NCh5NSl7Nip9Nit/NyyBOCyCOS2E",
"OS6FOi+GOjCHOzGIOzKJOzOKOzWLOjeLOjmMOjqNOTyNOD6NN0CNNkONNUWNM0eMMkmLMEyKL06KLVCJK1KHKVSGJ1aEJliDJFqBIluAIFx+H159HV97HGB6G2B4GmF3GWJ2GGN1F2N0FmN0FWRzFWRzFWRyFGRy",
"FGVyFGVyFGVyFGVxE2VxE2VyE2VyE2VyE2VyE2VyFGZzFGZzFGZzFGZzFGZ0FGZ0FGZ0FGd1FGd1FGd1FGd1FGd1FGd1FGd1E2d1E2d0E2d0E2ZzE2ZzEmVyEmRxEmRwEmNvEWJtEWFsEGBrEF9qEF5pEF1oEF1o",
"DlNfDlFeDk9dDk1cDkpbDkhaDkVYDkNXDkBWDj1VDjtVDjlUDjdUDjZVDjVVDjRWDjRXDjNYDjNZDzRaDzRcDzRdDzVeEDVfEDVgETZhEjZiEjZjEzZkFDZkFDVlFTVmFjRmGDRnGTNnGjJoGzFoHTBoHjBpHy9p",
"IC5pIS1pIixoIytoJCpoJClnJShnJSdmJSdmJiZlJiVlJiVkJiRkJyRkJyRkJyRkJyRkKCRlKCRmKSRmKSRoKiVpKyVqKyZsLCZtLSdvLihxLyhzMCl1MSl3Mip5NCt7NSt9Nix/Ni2BNy2COC6EOS6FOi+HOi+I",
"OzCJOzCKOzKKPDKLPDOMPDSNPDWNPDeNOziOOzmOOjuOOj2OOT+OOEGON0OONkWNNEeNM0mMMUuLME6KLk+JLFGIKlOGKVWFJ1eDJVmCI1qAIVt+IF19Hl57HV96G2B5GmF4GmJ3GWJ2GGN2F2R1FmR1FmV0FmV0",
"FWZ0FWZ0FWZ0FWd0FWd0FWd1FWd1FWd1FWh2FWh2FWh2FWh3FWh3FWh3FWl4FWl4FWl4FWl4FWl5FWl5FWp5FWp5FWp5FGp5FGp4FGp4FGl4FGl3E2l3E2h2E2h1E2d0EmZzEmZyEmVxEmRwEWRvEWNuEGJtEGJt",
"D1hmD1ZlD1RkD1JjD1BiD01hD0tgDkhfDkVeDkNdDkBdDj9cDj1dDztdDzpeDzlfDzlgDzlhDzliEDljEDlkEDlmEDpnETpoEjppEjtqEjtrEztsFDtsFDptFTptFjpuGDlvGTlvGjhwGzdwHTZwHjVxHzRxIDNx",
"ITJxIzFxJDBxJC9xJS5wJi5wJixvJytvKCtuKCpuKCltKSltKShtKShtKShtKidtKidtKidtKyduKyhvLChwLChxLSlyLil0Lyp2MCp3MCt5MSx7Mix9NC1/NC2ANS6CNi6ENy+FOC+HOS+IOjCKOjCKOzGLOzGM",
"OzGNPDKOPDKOPDOPPDOPPDSPPDWPPDWPPDeQPDiQOzmQOzuQOjyQOj6QOUCPN0KPNkSPNUaONEiNMkqNMEyLL06KLU+JK1GHKlOFKFWEJlaDJFiBIll/IVp+H1x9Hl17HV56HF95G2B5GmF4GWJ4GWN4GGR4F2V4",
"F2V4F2Z4FmZ4Fmd4Fmd4Fmd5Fmh5Fmh5Fml6Fml6Fml6Fml7Fml7Fml8Fml8Fmp8Fmp9Fmp9Fmp9Fmp9Fmp9Fmp9FWp9FWp9FWp9FWp9FWp8FWp8FGp7FGp6FGp5E2l5E2l4E2h3Emd2Emd1EmZ0EmZ0EmVzEWVy",
"EFxsEFtrEFlqEFdpD1RoD1JnD09mD01mD0plD0hkD0VkD0NkD0JkD0BkED9lED5mED5nED5oED1pET5rET5sEj5tEj9uEj9vEz9wEz9xE0ByFEBzFT90FT90Fj91GD91GT52Gj12Gzx3HDx3HTt3Hzp4IDl4ITh4",
"Izd4JDZ4JTV4JjR4JjJ3JzF3KDF3KTB2KS92Ki51Ki11Ki11Kyx0Kyx0Kyt0LCt0LCt1LSt1LSt1Lit2Lix3Lyx4Lyx5MC17MS18MS5+Mi5/My+BNC+DNTCENTCGNjGHNzGJODKKOTKLOTKMOjKNOjOOOzOPOzOP",
"PDOPPDOPPDOQPDOQPDOQPTSQPTSQPDWQPDWQPDeQPDiQPDmQOzqQOzuQOj2QOT+POECPN0KPNkSONUaNM0iMMUqLMEyKLk2ILE+HKlGFKVKEJ1SDJVWBJFd/Ilh+IFp9H1t8Hlx7HV16HF96G2B5GmB5GmJ5GWN5",
"GWR5GWV6GGV6GGZ6GGd7GGd7GGd8F2h8F2l9F2l9F2l+F2l+F2l/F2l/F2p/F2qAF2qAF2qAF2qAF2qAF2qAF2qAFmqAFmqAFmuAFmuAFmt/FWt/FWt+FWt+FGp9FGp8FGp7E2p7E2l6E2l5E2l5Emh4Emh3Emh3",
"EGBxEF5wEF1vEFtvEFluEFZtEFRtEFFsEE9rEExrEEprEEhrEEZrEEVsEURsEUNtEUJuEkJvEkJxEkJyEkJzE0N0E0N1E0R2FER3FER4FER5FUR6FUR6FkR7F0N7GEN8GUJ8GkJ9G0F9HUB+Hj9+Hz9+ID1/Ijx/",
"Izt/JDp/JTl/Jjh+KDd+KDZ+KTV9KjR9KjN9KzJ8KzF8LDF7LDB7LTB7LS97Li97Li97Li98Ly98Ly99MC9+MDB/MTCAMTCBMjGCMzGEMzKFNDKHNTOINTOJNjSLNjSMNzSNODWOOTWPOTWQOjWQOjWQOzWROzSR",
"OzSROzSRPDSQPDSQPDSQPDSQPDSQPDSPPDWPPDWPPDaPPDePOziPOzmPOzqPOjuPOT2POT+PN0GONkKONUSNNEaMMkiLMEmJL0uILU2GK06FKlCEKFGCJlOBJVSAI1Z+Ild+IVl9H1p8Hlt7Hl17HV57HF97G2B7",
"G2F7GmN8GmR8GmV9GmV9GWZ+GWd+GWd/GWd/GWiAGWiBGWmBGWmBGWmCGGmDGGmDGGmDGGmDGGmDGGqEGGqEGGqEGGqEGGqDF2qDF2qDFmuDFmuCFmuCFWuBFWuAFWuAFGt/FGt+FGp+E2p9E2p8E2p8E2p7E2p7",
"EWN3EWF2EWB2EV51EVx1EVp0EVh0EVVzEVNzEVBzEk9zEk1zEktzEkp0Ekh0Ekd1E0d2E0d3E0Z5E0Z6E0d7FEd8FEd9FEd+FUh/FUiAFUiAFkiBFkiCF0iCGEeDGUeDGkaDG0aEHEWEHUSEHkSFH0OFIUKFIkGG",
"I0CGJD+GJj2GJzyFKDuFKTqFKjmFKjiEKzeELDaELDaDLTWDLTSDLjSCLjSCLzOCLzODLzODMDOEMDOEMDOFMTSGMTSHMjSIMzWJMzWKNDWLNDaNNTaONTePNjeQNjeRNziSNziSODiTOTiTOTeUOTeUOjeUOjaT",
"OjaTOjWSOzWSOzWROzSROzSQOzSQOzSQOzSPOzSPOzSPOzWPOzaPOzePOziPOjmPOjqPOTyPOT2PNz+PN0CONkKNNESMM0WLMUeKMEiJLkqHLEyGK02FKU+EKFCCJlKBJVOAJFV/IlZ/IVh+IFl+H1t+Hlx+Hl5+",
"HV9/HWB/HGF/HGOAG2SAG2SBG2WCGmaDGmaDGmeEGmeEGmeFGmeFGmiGGWiGGWiGGWiHGWiHGWmHGWmHGWmHGWmHGWmHGGmHGGqHGGqGGGqGF2qGFmqFFmqFFmuEFWuEFWuDFWuDFGuCFGuBFGuBFGuAE2uAE2t/",
"EmV7EmR7EmJ7EmF6El96El16Elt5Elh5ElZ5ElR5ElJ5E1B5E096E056E0x7E0t8FEt9FEp+FEp/FEqAFUqBFUqCFUqDFUuEFUuEFkuFFkuFFkuGF0uHGEuHGUuHGUqIGkqIG0mIHEmJHUiJHkeJH0aKIEWKIkSL",
"I0SLJEOLJUGLJkCLKD+KKT6KKj2KKjyKKzuJLDqJLDqJLTmJLjmILjiILzeILzeILzeJMDeJMDeJMDeKMTeKMTeLMTiMMjiNMjiOMzmPMzmQNDmRNDqRNTqSNTqTNTqUNjqVNjqVNzqVNzqVNzqVODmVODmVODmU",
"ODiUOTeSOTeSOTaROTWQOTSPOjSPOjSOOjOOOjONOjONOjSNOjSNOzWOOjaOOjeOOjiOOjmOOTqOOTuOOD2ONz6NNkCMNUKMNEOLMkWKMUaJL0iHLUmGLEuFK0yEKU6DKE+CJlGBJVOAJFSAI1aAIleAIVmAIFqA",
"H1yAH12BHl+BHmCCHWGDHWKEHGOEHGSFHGWFG2WGG2aHG2aHG2aIGmaIGmeJGmeJGmeJGmeKGmeKGmeKGmeKGWeKGWiKGWiKGWiJGGmJGGmJGGmIGGqIF2qIFmqHFmqGFmqGFWuGFWuFFWuFFGuEFGuEFGuDFGuD",
"E2eAE2aAE2V/E2R/E2J/E2B/E15/E1x/E1p/E1h/E1Z/FFR/FFOAFFGAFFCBFFCCFU+DFU+EFU6FFU6FFk6GFk6HFk6IFk6IFk+JF0+JF0+KGE+KGE+KGE6LGU6LGU6LGk2MG02MHEyMHUyNHkuNH0qOIEqOIUmO",
"I0iPJEePJUaPJkWPJ0SPKEOPKUKOKkGOK0COKz+OLD+OLT6NLj2NLj2NLjyNLzyNLzyNLzyOMDyOMDyOMDyPMTyQMTyQMT2RMT2RMj2SMj6TMz6UMz6VMz6VND+WND+WND+XNT6XNT6XNT6XNT6WNj2WNjyVNjuV",
"NjuUNjqSNjmRNjiQNzePNzaONzWNNzWMODSMODSLODSLOTSLOTSLOjSLOjWMOjWMOjaMOjeNOjmNOTqNOTuNODyNNz2MNj+MNUCLNEKLM0OKMUWJMEaHL0eGLUmFLEuFKkyEKU6DKFCCJlGCJVOCJFWCI1aCIliC",
"IVqDIVuDIF2EH16EH2CFHmGGHmKGHmOHHWSIHWSJHWWJHGWKHGWKG2aLG2aLG2aLG2aMG2aMGmaMGmeMGmeMGmeMGmeMGmeMGWiMGWiMGWiLGGmLGGmLGGqKF2qKFmqJFmuJFmuIFWuIFWuHFWyHFWyHFGyGFGyG",
"E2iFE2eEE2aEE2WEE2SEFGKEFGCEFF6FFFyFFFuFFFmFFVeGFVaGFVSHFlOIFlKIFlKJFlGKF1GKF1GLF1CMF1CMGFCNGFCNGFCNGFCOGFCOGFCOGFCOGVCPGVCPGVCPGlCPG0+QG0+QHU6QHk6RH02RIEySIUyS",
"IkuSI0qSJEqTJUiTJkeTKEeTKUaTKUWTKkSTK0OTK0OSLEKSLUGSLUGSLkCSLkCSL0CSL0CTL0CTL0CTMECUMECUMECVMECVMUGWMUGXMUGXMUGYMUKYMkKZMkKZMkKaM0KaM0KaM0GaM0GZNECYNECYND+XND6W",
"ND2VNDyTNDuSNDqRNDmPNTiONTaNNTWMNTWLNjSKNjSKNzOKNzOKODOKODSLOTSLOTWMOjWMOjaNOTeNOTmNOTqNOTuNODyNNz2NNj+MNUCMNEGLM0OKMUSJMEaIL0eHLUmGLEqGKkyFKU6FKFCFJ1GFJlOFJVWF",
"JFeGI1mGIlqHIVyHIV2IIF6JH2CKH2GLHmGLHmKMHmOMHWONHWSNHWSOHGWOHGWPG2WPG2WPG2WQG2WQG2WQGmaQGmaQGmaQGmaPGWePGWePGWeOGWiOGGiOGGmNF2mNF2qMFmqMFmqMFmuLFWuLFWuLFWuKFWuK",
"FWiIFWiIFWeIFWaIFWSIFWOJFWGJFWCJFl6JFlyKFluKF1mKF1eLF1aMF1WMGFSNGFSNGVOOGVKOGVKPGVKPGVKPGVGQGlGQGlGQGlGQGlGQGlGQGlGQGlGQGlGQGlGQG1GRG1CRHFCRHVCSHlCSH0+TIE+TIE6T",
"IU2UIk2VJEyVJUuVJkuWJ0qWKEmWKUiWKkeWKkeWK0aWLEWWLEWWLUSWLUSWLUSWLkSWLkOWL0OWL0OXL0SXL0SXL0SXMESYMESYMESZMEWaMEWaMEWbMEWbMUWbMUWbMUWbMUWbMUWbMUSaMUOZMkKYMkGXMkCW",
"Mj+UMj6TMj2RMjuQMjqOMjmMMziLMzaKNDWJNDSINTSINTOHNjOINzOINzOIODOJOTOKOTSLOjWLOjWMOjaMOjeNOjmNOjqNOTuNODyNNz2MNz+MNkCLNEGLM0KKMkSJMEaIL0eILUmHLEuHK0yHKk6HKVCHJ1KH",
"JlSIJlaIJViJJFmKI1uLIlyLIV2MIV6NIGCNIGCOH2GPH2KPHmKQHmKQHmORHWORHWORHGORHGSRHGSSHGSSHGSSG2SSG2WRG2WRG2WRGmaRGmaRGmaQGWeQGWeQGWiPGGiPGGmOF2mOF2qOF2qNFmqNFmqNFmuN",
"FWiLFWiMFWeMFWaMFmWMFmOMFmKMFmCNF1+NF12OF1uOGFqPGFmPGVeQGVaQGVWQGlWRGlSRGlSRGlORGlKRGlKRGlKRGlKRGlGRGlGRGlGRGlGQGlGQGlGQGlGQGlGQG1GRG1GRG1GRHFGSHVCSHlCTH1CTH1CU",
"IE+VIU+WIk6WI06WJE2XJUyXJkyXJ0uYKEuYKUqYKkqYKkmYK0iYK0iYLEeYLEeYLEeYLEeYLUeZLUeZLUeZLUeaLUeaLUeaLUebLkibLkibLkicLkicLkicLkicLkicLkicLkecL0ebL0abL0aaL0WYL0SXL0OW",
"L0KUL0CSLz+RLz2PLzyNMDqLMDmKMDiIMTaHMTWGMjSGMzSGNDOFNDOGNTKGNjKHNzOIODOIODOKOTSLOjWLOjWMOjaMOjiNOjmNOTqNODuNODyNNz2MNj+MNUCMNEGLMkOLMUWKMEaKLkiJLUqJLEyJK06JKVCK",
"KFGKJ1OLJlWLJVeMJFiMI1qNIluOIVyPIV2QIF6QIF+RH2CRH2CSHmGSHmGSHmGTHWGTHWKTHGKTHGKTHGKTHGKTHGOTG2OTG2OTG2STG2STGmWSGmWSGmaSGWaSGWaRGWeRGGeRF2iQF2iQF2iQF2mQFmmQFmmP",
"FmiPFmeQFmaQFmaQFmWRFmORF2KRF2CRF1+SGF2SGVySGVuTGlmTGliTGleTG1aUG1WUG1SUG1SUG1OUHFKUHFKTG1GTG1GTG1GSG1GSG1GRGlGRGlCRGlCQGlCQGlCQGlCRGlCRG1CRG1GSHFGSHFCTHVCUHlCV",
"H1CWIFCXIVCXIk+YIk+YJE+ZJU6ZJU6aJk2aJ02bJ0ybKEybKUubKUubKkubKkqbKkqbK0qcK0qcK0qcK0qcK0qcK0qcK0qdK0udK0udK0udK0ueK0ueK0ueLEueLEueLEudLEqdLEqcLEmcLEmbLEiZLEaYLEWX",
"LESVLEOTLEGRLECPLD6NLDyLLTuJLTmILTiHLjaGLzWFMDSFMTSEMjOFMzOFNDKGNTKHNjKINzOJODOKODSLOTSMOjWNOjaNOjeOOjiOOjmPOTqPODuPNzyONj6ONT+ONEGNM0KNMUSNMEaNL0eMLUqMLEuNK02N",
"Kk+NKVGOJ1OOJlWPJVaQJFiRI1mRIluSIVySIVyTIF2TH16UH1+UHl+VHmCVHmCWHWCWHWCWHGCWHGCWHGGWHGGWHGGWG2GWG2KWG2KWG2KVGmOVGmOVGmSUGmSUGWWUGWWUGWaTGGaTF2eTF2eTF2eTF2iTF2iS",
"FmeSFmaSFmaSF2WTF2STF2KTGGGUGGCUGV+UGV2VGlyVGlqVG1mWG1iWHFeWHFaWHFWWHFSWHVOVHVKUHVGUHVGTHFCTHFCSHFCRG0+RG0+QG0+PGk+PGk+OGk+OGk+OGk+OGk+OGlCPGlCQG1CQG1CRHFCSHFCT",
"HVCUHlCVH1CWIFCXIVCYIlCZIlCZI1CaJE+bJU+bJU+bJk6cJ06cJ06cJ02cKE2cKE2cKE2dKU2dKU2dKU2dKU2dKU2dKU2dKU2dKU2eKU2eKU6eKU6eKU6eKU6eKU2eKU2dKU2dKUycKUycKUubKUqZKUmYKUiW",
"KUaUKUWTKUSRKUKPKUCNKj+LKj2JKjuHKzqGKziFLDeDLTWDLjWDLzSDMDODMTOEMzKFNDKGNTOHNjOINzOJODSLODSMOTWNOjaOOjeOOjiPOTmQOTqQODuQNzyQNj6QNT+QNEGPM0KPMUSPMEaPL0iPLUqPLEyP",
"K06QKVCQKFGRJ1ORJlWSJVaSJFiTIlmUIVqUIVuVIFyVH1yWH12WH12WHl6XHl6XHV6XHV+XHF+XHF+XHF+XHF+XHGCXG2CXG2CXG2CXG2GXGmGXGmKWGmKWGmOWGWOWGWSVGWSVGGWVGGWUF2WUF2aUF2aUF2aU",
"F2aUF2aUF2WVF2SVGGOVGWKWGWGWGWCXGl6XGl2XG1uXG1qXHFmXHFeXHVaXHlWXHlSWHlOWHlKVHlGUHlCTHk+SHk+RHU6QHE6PHE2OG02NG02MGk2LGk2LGk2KGU2KGU2LGU6LGU6LGU+MGk+NGk+OGlCQG1CR",
"HFCSHFCTHVGUHlGWH1GXIFGYIFGZIVGZIlGaIlGbI1GbJFGcJFCcJVCcJVCcJlCdJlCdJlCdJlCdJlCdJlCdJlCdJlCdJlCdJlCdJlCeJlCeJlCeJlCeJlCdJlCeJlCdJlCdJk+cJk+cJk+bJk6aJk2ZJkyYJkuW",
"JkmUJkiSJkaRJkWOJkOMJkGKJz+IJz6HJzyFKDqDKTmCKjiCKzaBLDWBLTWCLzSCMDSDMTOEMzOGNDOHNTOINjSJNzSLODWMODWOOTaOOTiQOTiQOTmRODuRODyRNz2SNj+SNUCSNEKRMkSRMUWRMEeRLkmSLEuS",
"K02SKk+SKVCTJ1KTJlSUJVWUJFeVIliVIVmWIVqWIFuXH1yXH1yXHl2XHl2YHV2YHV2YHF2YHF6YHF6YHF6YG16YG16YG1+YG1+YG1+YGmCXGmCXGmCXGmGXGmGXGWKXGWKWGWOWGGOWGGSWGGSWF2SWF2WWF2WW",
"F2WXGGWYGGSYGWOYGWKYGWGZGmCZGl+ZG16ZHFyZHFuZHVqZHliZHleZH1aYH1SYH1OXH1KWH1CVH0+UH06TH02RHk2QHkyOHUuNHEuLHEuKG0qJGkqIGkqHGUuHGUuHGUuHGEyHGEyIGE2JGU2KGU6LGU+NGlCO",
"GlCQG1GRG1GTHFGUHVKVHlKXH1KYH1KZIFKaIFKaIVKbIlKcIlKcIlKdI1KdI1KdI1KdJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeI1KeI1KeI1KdI1KdI1KdI1GcI1GbI1CaI1CZI06YI02X",
"I0yVI0uTI0mRI0iPI0aNJESLJEKJJEGHJT+GJT2EJjyDJzqCKDmBKjiBKzeBLDaCLTWDLzWEMDWFMjWHMzWINTWKNjWLNzaNNzaOODePODiRODmSODqTODuTODyUNz2UNj+UNUGUNEKUMkSUMUaUMEeULkmVLUuV",
"K02VKk+VKVCWJ1KWJlOXJVWXJFaXIliYIViYIFqYIFuZH1uZHlyZHlyZHVyZHVyZHF2ZHF2ZHF2ZG12ZG12ZG12ZG12ZG16ZG16ZGl6ZGl6ZGl+YGl+YGmCYGWCYGWGYGWGYGWKYGGKYGGKYGGOYGGOYF2OYF2OY",
"GWOZGWOZGWKZGmKZGmGaGmCaG16aG12aHFyaHVuaHlmaHliaH1aZH1WZIFOYIFKXIFCWIE+VIE6TIE2SIEuQIEqOH0mMHkiKHkiJHEeHHEeFG0eEGkeDGUeCGUeCGEeBF0iBF0iCF0mDF0qEF0uFF0yGF0yIGE2K",
"GU6LGU+NGlCPG1GRG1GSHFKUHVKVHVKWHlOYH1OZH1OZIFOaIFObIFObIVOcIVOcIVOcIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOcIVOcIVOcIVOcIVObIVKaIVKaIVGZIVGYIVCXIU+W",
"IU6UIU2TIUuRIUqPIUiNIUeLIUWJIUOHIkGGI0CEIz6DJDyCJTuBJjqBKDmBKTiBKzeCLDaDLjaELzaGMTaHMjaJNDaLNTeNNjeONziPNzmRNzqSODuTNzyUNz2VNz6VNkCWNUGWNEKWMkSXMUaXMEeXLkmXLUuX",
"K02XKk6YKFCYJ1KYJlOYJFWYI1aZIleZIViZIFiZH1qZH1qZHluZHVuZHFuZHFuZHFuZG1uZG1yZG1yZG1yZGlyZGlyYGlyYGlyYGl2YGl2YGl2YGV2YGV6YGV6YGV+YGV+YGV+YGGCYGGCYGGGYGGGYF2GYF2GY",
"GWKaGmGaGmGaGmCaG1+aG16aHF2aHVuaHlqaHliaH1eaIFWZIFSZIVKYIVGXIU+VIU6UIUySIUuRIUmOIUiMIEeKH0aIH0WGHkSEHEOCG0OAG0J+GkJ9GUJ8GEN7F0N7F0R7FkR7FkV8FkZ+Fkd/FkiAFkmCF0uE",
"F0yGF02JGE6KGU+MGlCPGlGQG1GSG1KTHFKUHFOWHVOXHVOYHlOYHlOZH1OZH1SaH1SaH1SaH1SbH1SbH1SbH1SbH1SbH1SbH1SbH1SbH1SaH1SaH1SaH1SaH1SaH1SaH1OaH1OZH1OZH1OZH1KYH1KXH1GWH1CV",
"H1CUH06SH02RH0yPH0qNH0mLH0eJH0WIIESGIEKEIUCDIj+CIz2BJDyBJTuBJzqBKDmCKjiCKziELTeFLjeHMDeIMTiKMziMNDmONTmQNjqRNjuTNjyUNj2VNj6WNj+XNUGYNEKYM0OYMkWYMUaZL0iZLUqZLEuZ",
"K02ZKU+ZJ1CZJlKZJVOZJFSZIlWZIVaZIFeZH1iZH1iZHlmZHVmZHFqZHFqYG1qYG1qYG1qYGlqYGlqYGlqXGlqXGlqXGlqXGVuXGVuXGVuXGVuXGVyXGVyXGVyXGV2XGF2XGF2XGF6XGF6XGF6XGF6XF1+XF1+X",
"Gl+bGl+bG16bG12cHFycHFucHVqbHlmbH1ebIFabIFSaIVOZIVGZIk+XIk6VIkyUIkqSIkmQIkeOIkaLIUSJIEOGIEKEH0GBHj9/HD98Gz57Gj55GT53GD52Fz51Fj51Fj91FUB2FUF2FUJ4FUN5FUR7FUZ9FUd/",
"FkiCFkqEF0uGF0yJGE2LGE+NGVCOGlCQGlGSG1KTG1KUG1KVHFOWHFOXHFOYHVOZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHFSZHFSZHFOYHFOYHFOYHFOYHFOXHFOXHFKWHFKWHFGV",
"HFCUHFCTHE+RHE2QHUyOHUuNHUmLHUeJHkaIHkSGH0OFIEGEIUCDIT6CIz2CJDyCJjuDJzuDKTqFKjqGLDqILTqJLzqLMDqNMTqPMzuRNDyTNDyUNT2VNT6XNUCYNEGZNEKaM0OaMkWaMUabL0ebLkmbLEubK0yb",
"Kk2bKE+bJ1GbJVKbJFObIlSaIVWaIFaaH1aaHleaHleZHViZHFiZG1iZG1iYGliYGliXGliXGliXGViWGViWGViWGViWGViWGViWGViWGVmWGVmWGFmWGFqWGFqWGFqWGFuWGFuWGFuXGFyXF1yXF1yXF1yXF1yX",
"G12bG1ybHFybHFubHVqbHlmbHlibH1abIFWaIVOZIVKZIlCXIk6WI0yVI0qTJEiRJEePI0WMIkOJIkKHIUCEID6BID1+Hzx7HTt4HDp2GzpzGjlxGDlwFzlvFjluFTpuFTpuFDtuFDxvFD1xFD9yFEB0FEJ2FEN5",
"FEV7FUZ+FUiAFkmDFkuFF0yIF02KGE6LGE+NGVCPGVGQGlGSGlKTGlKUGlKUG1OVG1OVG1OWG1OWG1OWG1OWG1OWG1OWG1OWG1OWG1OWG1OVG1OVG1OVG1OVG1OVG1OVG1OVG1OVG1OVG1KVG1KUG1KUG1KUG1GT",
"G1GSG1CSG0+QG0+PG02OG0yNG0uLG0mKHEiIHEeHHUWGHkSFH0KEIEGDIUCDIj+DIz6DJT2EJjyFKDyGKTyIKzyJLDyLLjyNLzyPMD2RMT2TMj6VMj+WMkCYMkGZMkKaMkSbMUWbMEabL0icLkmcLEucK0ycKk2c",
"KE+cJ1CbJVGbJFKbIlObIVSaIFWaH1WaHlaZHVaZHFaYHFaXG1aXGlaWGlaWGlaVGVaVGVaUGVaUGVaUGFaTGFaTGFaTGFaTGFaTF1aTF1aTF1aTF1eTF1eUF1eUF1iUF1iUF1iUF1mUF1mUF1mVF1mVF1mVF1qV",
"HFubHFqbHFmbHVibHleaH1aaH1WaIFOZIVKYIlCXIk6WI0yVJEuTJEmRJEePJEWNJEOKJEGHIz+EIj2BITx+IDp7Hzh3Hjd1HDZxGzVvGjVsGTRqFzRpFjRnFTRmFDVmFDVmEzZnEzhoEzlpEjprEzxtEz1vEz9y",
"E0F0FEJ3FER6FEZ8FUd/FUmBFkqEFkuGF0yIF02KF06MGE+NGFCOGVCPGVGQGVGRGVGRGVKSGVKSGVKSGVKSGVKSGVKSGVKSGVKSGVKSGVKRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGR",
"GVGQGVCQGVCPGU+OGk6OGk2NGkyLGkuKGkqJG0mIG0iHHEaGHUWFHkSFH0OEIEGEIUGFIkCFJD+GJT+HJz6JKD6KKj6MKz6OLD+QLkCSL0CTL0GVMEKXMEOYMESZMEWbMEabL0ecLkidLUmdLEudK0ydKk2dKE+d",
"J1CcJVCcJFGbIlKbIVOaIFOaH1SZHlWYHVWYHFWXG1WWG1WVGlWUGlSUGVSTGVSSGFSRGFORF1OQF1OQF1OQF1OPF1OPF1OPF1OPF1OPF1OPF1OPF1SQF1SQF1SQF1WQF1WRF1WRF1aRF1aSF1aSF1aSF1aSF1eT",
"HVmbHlibH1eaH1eaIFWaIVSZIVOZIlGYI1CXI06VJEyUJUqTJUiRJUaOJkSMJUKJJT+GJT6DJDyAIzp8Ijh5ITZ1IDVyHjNvHTJsGzJpGjFmGDBkFzBiFjBhFTBgFDFfFDFfEzJgEjRhEjVjEjZlEjhnEjppEjts",
"Ez1uEz9xFEF0FEN3FUR5FUZ8Fkd/FkmBFkqDF0uFF0yHF02JGE6KGE+LGE+MGFCNGFCNGFCOGFCOGFGOGFGOGFGOGFGOGFCOGFCOGFCOGFCOGFCNGFCNGFCNGFCNGFCNGFCNGFCOGFCOGFGOGFGOGFGOGFGOGFGP",
"GVGPGVGPGVCOGVCOGVCOGk+NGk6MGk2LGk2LG0yKG0uJG0mIHEiIHUeHHkaHH0WHIESHIUSII0OIJEOJJkKKJ0KMKEKOKkKQK0ORLEOTLUSVLkSXLkWYL0aaL0ebL0icLkmdLkqeLUueLEyeK02eKk6eKFCeJ1Ge",
"JlGdJFKcI1OcIlObIVOaIFSZH1SYHVSXHVSWHFSVG1SUGlOTGlOSGVORGVOQGFKPGFKOGFGNF1GNF1GMF1GMF1GMF1GLF1GLF1GLF1GLF1GLF1GMF1GMF1KMF1KNF1KNF1KNF1OOF1OOF1OOGFOPGFSPGFSQGFSQ",
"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",
"H0aJIEWIIESIIUOHIUKGIkCFIj+DIz2CIzuAIzl9JDd7JDV4IzN1IzFyIi5uIixrISpnIChjHiZfHSVbHCNXGiFTGSBQFx9MFh5JFR1HExxEEhxCERtBEBs/Dxs+Dxw+Dhw+DR0/DR4/DR9BDSBCDSFEDSNGDSRJ",
"DSZLDihODipRDytTDy1WDy9ZEDFbEDJeEDRgETVjETZlEThnETloETppEjprEjtsEjxsEjxtEjxtEjxtEjxuEjxtEjxtEjxtEjxtEjxtEjxsEjtsEjtsEjtsEjtsEjxtEjxtEjxuEj1uEj5vEj5xEj9yE0BzE0J1",
"FEN3FER5FEV7FEZ9FUd+FUiAFUmCFUuEFkyFFkyGFk2IF02JF06KF06LGE6MGU6NGk6NGk+PG0+QHE+QHE+RHU+SHk+UH0+VIFCWIFCXIVCYIVGaIlGaIlGbIlKcIlKcIlKcIVKcIVKcIFKbIFKaH1KYHlKXHVGV",
"HFGUG1CSG0+PGk6NGU2KGEyIF0qFFkiCFkeAFUZ9FUR7FEN4FEJ2FEB0Ez9yEj5xEj1vEjxuEjxtEjtsEjtrEjpqETpqETpqEjpqEjpqEjpqEjtrEjtrEjtsEjtsEjxtEzxuEzxuFDxvFD1wFD1wFD1xFD1xFT1y",
"H0KDH0GDIECCID+CIT6AIT1/Ijt+Ijl8Ijd6IjV3IzN1IjFyIi9vIi1sIStoIClkHydhHiVdHSNZGyJVGiBSGB5OFx1KFhxIFBtFExtCEhpAEBk+EBk8Dxk7Dhk6DRk6DRo6DBo6DBs7DBw8DB0+DB4/DCBBDCFE",
"DSNGDSRIDSZLDShNDilQDytSDy1VDy5YDzBaEDFcEDJeEDNgEDRhEDVjETZkETdlETdlETdmEThmEThnEThnEThnEThmEThmETdmETdmETdmETdlETdlETdlETdlETdmEThmEThnETloETlpETpqEjtsEjxtEj5v",
"Ej9xEkBzE0J1FEN4FEV6FEZ8FEd+FUmAFUqDFUuFFkyGFk2IFk6JF06LF0+MGE+NGFCOGVGQGlGRG1GSG1GTHFGUHFGVHVKWHlKXH1KYH1KZIFOaIFObIFObIFOcIFScIFSbH1SbH1SaHlOZHVOYHVKWHFKVG1GT",
"G1CQGk6OGU2LGEyJF0qGFkmDFkeAFUZ9FUR6FEJ4FEF1Ez9yEj5wEjxuEjtsETpqETloEThnETdmETdlETZkETZkEDZjEDVjETVjETVjETZkETZkETZlETZlETdmETdmEjdnEjhoEjhoEjhpEzhqEzlqFDlqFDlr",
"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",
"FyNQFyJQFyJPFyFPFyFOFyBNFx9MFx5KFh1JFhxHFhtFFRpEFRlCFBhAExc+Ehc8EhY6ERU4EBQ2DxM0DhMyDhIxDRIwDBIvDBEtDBEsCxEsCxErCxErChArChAqChAqChEqChEqChErChErChErChErChIsChIs",
"ChMtChMuChMvCxQwCxUwCxUxCxYyCxczCxc0Cxg1Cxg2Cxg2Cxk3DBk3DBo4DBo4DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo4DBo4DBo5DBo5DBo5DBs5DBs6DBw6DBw8DB09DB0+DB4/DR9B",
"DSFDDSJFDSRIDiZKDihNDilQDytTEC5XEDBaETJeETVhETdlEjloEjtsEz5vE0ByFEJ2FER4FUV7FUd9FUh/FkmBFkqDFkuEFkuFFkuFFkuFFkuFFkuFFkqEFkqCFkmBFkd/FUZ8FUR6FUN3FEF1Ez9xEzxuEjpq",
"EjhnETVjETNfEDFcEC9YECxVDypRDihODiZLDiRIDSNGDSFDDSBBDB4/DB0+DB08DBw7DBs6DBo5DBo5DBo4DBk4DBk4DBk3DBk3DBk3DBk4DBk4DBo4DBo4DBo5DBo5DBo5DBo6DRs6DRs7DRs7DRs7DRs8DRs8",
"FR9KFR9JFR5JFR5IFR1HFR1GFRxFFBtEFBpDFBlBExlAExg+Ehc9EhY7ERY5ERU3EBQ2DxM0DhMzDhIxDRIwDRIvDBEuDBEtCxEsCxErCxArCxAqChAqChAqChAqChAqChAqChAqChAqChAqChEqChErChErChEr",
"ChIsChIsChItChMtChMuChQvCxQwCxQwCxUxCxUyCxYyCxYzCxczCxc0Cxc0Cxc1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxc1Cxc1Cxc1Cxc1Cxc1Cxg1Cxg1Cxg2Cxg2Cxk3DBo4DBo5DBs6DBw8",
"DB0+DR9ADSBCDSJEDSRHDiZKDihNDipQDyxUEC5XEDBaETJeETVhEjdlEjloEjtsEz1vEz9yE0F0FEJ3FER5FUV7FUZ8FUd+FUd+FUd/FUd/FUd/FUd+FUZ9FUZ8FUV6FUN4FEJ2E0BzEz5wEzxtEjpqEjhnETVj",
"ETNfEDFcEC9YECxVDypRDihODiZLDiRIDSJFDSFCDR9ADB4+DB08DBw6DBo5DBo4Cxk3Cxg2Cxg1Cxc1Cxc0Cxc0Cxc0Cxc0Cxc0Cxc0Cxc0Cxc0Cxc0Cxc1Cxc1DBc1DBg1DBg2DBg2DBg2DBg3DBg3DBg3DBg3",
"ExxEExxEExtDExtDExpCExpCExlBEhlAEhg+Ehc9Ehc8ERY6ERU5EBQ4EBQ2DxM1DhM0DhIyDRIxDRIwDBEvDBEuCxEtCxEsCxAsCxArChArChArChArChAqChAqChAqChAqChAqChAqChAqChArChArChErChEr",
"ChEsChEsChEsChItChItChIuChMuChMvChMvCxQwCxQxCxQxCxUxCxUyCxUyCxUyCxUyCxUzCxYzCxYzCxYzCxYzCxYzCxUzCxUzCxUyCxUyCxUyCxUyCxUyCxUyCxUzCxYzCxYzCxY0Cxc1Cxc1Cxg2Cxg3DBk5",
"DBo6DBw8DB0+DB5ADSBDDSJFDSRIDiZLDihODypRDyxVEC5YEDBbETJfETViETdmEjlpEjtsEzxuEz5xEz9zE0F1FEF2FEJ3FEN4FEN5FEN5FEN5FEJ4FEJ3FEF2E0B0Ez9yEz1wEjttEjlqEjdnETVkETNgEDFd",
"EC9ZECxWDypTDihPDiZMDiRJDSJGDSFDDR9BDB0/DBw8DBs7DBo5Cxg3Cxg2Cxc1Cxc0CxYzCxYzCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUzCxUzCxUzCxYzDBY0DBY0DBY0DBY0DBY1",
"ERk/ERk+ERg+ERg9ERg9ERc8ERc7ERc7ERY6EBU5EBU4DxQ3DxQ2DhM0DhMzDRIyDRIxDRIwDBEvDBEuDBEtCxEtCxAsCxAsChArChArChArChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChArChAr",
"ChErChErChErChEsChEsChEsChItChItChItChIuChMuChMvChMvChMvChMvChMwChQwCxQwCxQwCxQwCxQwCxQwCxQwCxQwCxQwChQwChMwChMwChMwChMwChMwCxQwCxQwCxQxCxQxCxUxCxUyCxYzCxY0Cxc1",
"Cxg2Cxk4DBo6DBw8DB0+DB5ADSBDDSJFDSRIDiZLDihODypRDyxVEC5YEDBbETJfETRiETZlEjhnEjlqEjtsEjxuEz1vEz5wEz5xEz5yEz5yEz5xEz5xEz1wEzxuEjtsEjprEjhoETdmETVjETNgEDFcEC9ZECxW",
"DypTDihPDiZMDiRJDSJGDSFDDR9BDB0+DBw8DBo6Cxk4Cxg3Cxc1Cxc0CxYzCxUyCxQxCxQxCxQwChMwChMvChMvChMvChMvChMvChMvChMvCxMvCxMvCxMwCxMwCxMwCxQwCxQxCxQxCxQxCxQxCxQxCxQxCxQy",
"EBc6EBc5EBY5EBY5EBY4DxU4DxU3DxU3DxQ2DhQ1DhM0DhMzDhMyDRIxDRIxDRIwDBEvDBEuDBEtCxEtCxAsCxAsCxArChArChArChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAq",
"ChAqChArChArChErChErChErChEsChEsChEsChEsChItChItChItChItChItChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChMuChMvChMvChMwCxQwCxQxCxUy",
"CxYzCxc1Cxg2Cxk4DBo6DBw8DB0+DB5ADSBDDSJGDSRIDiZLDihODypRDyxVEC5XEC9bEDFdETNgETRiETZkETdmEjhoEjlpEjlqEjlqEjpqEjlqEjlpEjhoEjdnETZlETVjETNgETJeEDBbEC5YECxWDypSDihP",
"DiZMDiRJDSJHDSFEDR9BDB0+DBw8DBo6Cxk4Cxg2Cxc1CxYzCxUyCxQxCxQwChMwChMvChMuChIuChIuChItChItChItChItChItChItChItChItChItChIuChIuChIuChIuCxIuCxIuCxIvCxMvCxMvCxMvCxMv",
"DhU3DhU3DhQ2DhQ2DhQ2DhQ1DhM1DhM0DRM0DRMzDRIyDRIyDRIxDBIwDBEwDBEvCxEuCxEuCxAtCxAtCxAsChAsChAsChAsChArChArChArChArChArChArChArChArChArChArChArChArChArChArChArChAr",
"ChArChArChArChArChAsChAsChAsChEsChEsChEsChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChIuChIuChIuChIvChMvChMwChMx",
"CxQyCxUzCxY0Cxc1Cxg3Cxk5DBo7DBw9DB0/DB5BDSBEDSJHDSRJDiZMDihPDilSDytVECxXEC5aEDBcEDFeETJgETNhETRiETRjETRjETRjETRjETRiETNhETJgEDFeEDBcEC9aEC1YDytVDypSDihQDiZNDiRK",
"DSNIDSFFDR9CDB1ADBw9DBo7Cxk5Cxg3Cxc2CxY0CxUzCxQyChMxChMwChMvChIvChIuChIuChItChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEuChEuChEuChIuChIuCxIuCxIu",
"DRQzDRQzDRQzDRQzDRMzDRMyDRMyDRMyDBMxDBMxDBIwDBIwDBIvDBIuCxIuCxItCxEtCxEtCxEsChEsChEsChEsChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChEr",
"ChErChErChErChErChErChErChErChErChEsChEsChEsChEsChEsChEsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChItChItChItChIuChMuChMv",
"ChMvChQwCxUyCxUzCxY0Cxc1Cxk3Cxo5DBs7DBw9DB4/DR9BDSFEDSNGDSRJDiZLDidODilQDypSDyxVDy1XEC5YEC9ZEDBaEDBbEDBcEDBcEDBbEDBbEC9aEC5YEC1XDyxVDytTDilRDihPDiZMDSVKDSNHDSFF",
"DSBCDB5ADB0+DBs8DBo5Cxk4Cxg2Cxc0CxYzCxUyChQxChQwChMvChMuChIuChItChItChItChIsChIsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChIsChIsChIsChIsChItChItChItChItChItChIt",
"DBMxDBMxDBMxDBMwDBMwDBMwDBIwDBIvDBIvDBIvCxIuCxIuCxItCxItCxEtCxEtChEsChEsChEsChEsChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChEr",
"ChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChEsChEsChEsChEsChEsChEsChEsChEsChEsChErChErChErChErChErChErChEsChEsChEsChEsChIsChIsChItChItChIt",
"ChMuChMuChQvChQwCxUyCxYzCxc0Cxg2Cxk3Cxo5DBs7DB09DB4/DB9BDSFDDSJGDSRIDSVKDiZMDidODilQDipRDipSDytTDytUDyxUDyxUDytUDytTDytSDipRDilQDihODidMDiVLDSRIDSNGDSFEDSBCDB5A",
"DB0+DBw8DBo6Cxk4Cxg2Cxc0CxYzCxUyChQxChQwChMvChMuChItChItChItChIsChIsChEsChEsChEsChErChErChErChErChErChErChErChErChErChErChEsChEsChEsChEsChEsChEsChEsChEsChEsChEs",
"CxIwCxIwCxIvCxIvCxIvCxIvCxIvCxIvCxIuCxIuCxEuCxEuCxEtChEtChEtChEtChEtChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEs",
"ChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEtChEtChItChIt",
"ChIuChIuChMvChMwChQwChQxCxUzCxY0Cxc1Cxg3Cxk4Cxo6DBs8DB0+DB5ADB9BDSBDDSFFDSNHDSRIDSRKDiVLDiZMDiZNDidODidODidODidODidNDiZNDiZMDSVKDSRJDSNHDSJGDSBEDB9CDB5ADB0+DBs8",
"DBo6Cxk5Cxg3Cxc1CxY0CxUzChQyChQxChMwChMvChIuChIuChItChItChEtChEtChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEs",
"DBIuDBIuDBIuDBIuDBIuCxEuCxEuCxEuCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEtCxEt",
"CxItCxItCxIuCxIuCxMvCxMwCxQwCxQyCxUzDBY0DBc1DBg3DBk4DBo6DBs7DRw9DR0+DR5ADR9CDSBDDSFEDSFFDiJGDiJHDiNHDiNIDiNIDiNHDiNHDiJGDiJGDSFEDSBDDR9CDR5ADR0/DRw9DBs8DBo6DBk4",
"DBg3DBc1DBY0CxUzCxUyCxQxCxMwCxMvCxMuCxIuCxIuCxItCxEtCxEtCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEtCxEtCxItCxItCxIuCxIuCxMvCxMwCxQxCxQyDBUzDBY0DBc1DBg2DBg4DBk5DRo6DRs7DRw9DR0+DR0/DR5ADR5BDR9BDR9CDR9CDR9CDR9CDR9CDR5BDR5ADR4/DR0+DRw9DRs8DRo7DBk5DBk4DBg3DBc1",
"DBY0DBUzCxUyCxQxCxMwCxMvCxMvCxIuCxIuCxItCxEtCxEtCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEuCxEuCxIuCxIuCxIvCxIvCxMwCxMxCxQyCxQzDBU0DBY0DBY1DBc2DBg4DBk5DBk6DBo7DRo8DRs8DRs9DRw9DRw+DRw+DRw+DRw+DRw9DRs9DRs8DRo8DBo7DBk6DBk5DBg4DBc3DBc2DBY1DBU0",
"CxQzCxQyCxMxCxMwCxMwCxIvCxIvCxIuCxEuCxEuCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEtCxEtCxEuCxIuCxIuCxIvCxIvCxMvCxMwCxQxCxQxCxUyDBUzDBY0DBY1DBc2DBc2DBg3DBg4DBk5DBk5DBk5DBk6DBk6DBk6DBk6DBk6DBk5DBk5DBg4DBg3DBg3DBc2DBY1DBY0DBUzCxUyCxQy",
"CxQxCxMwCxMwCxMvCxIvCxIuCxIuCxEuCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxIt",
"CxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxIt",
"CxItCxItCxItCxItCxItCxItCxIuCxIuCxMuCxMvCxMvCxMvCxQwCxQwCxQxCxUyCxUyDBYzDBY0DBY0DBc1DBc1DBg2DBg2DBg2DBg2DBg2DBg2DBg2DBg2DBc1DBc1DBc0DBY0DBYzCxUzCxUyCxUxCxQxCxQw",
"CxQwCxMvCxMvCxMuCxMuCxIuCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxIt",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIvCxIvCxMvCxMvCxMwCxMwCxQxCxQxCxQxCxQyCxUzCxUzCxUzCxU0DBY0DBY0DBY1DBY1DBY1DBY1DBY0DBY0CxY0CxUzCxUzCxUzCxUyCxQyCxQxCxQxCxMwCxMw",
"CxMwCxMvCxMvCxIvCxIvCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIvCxIvCxMvCxMvCxMwCxMwCxMwCxQxCxQxCxQxCxQxCxQyCxQyCxUyCxUyCxUyCxUyCxUyCxUyCxQyCxQyCxQxCxQxCxQxCxQxCxMwCxMwCxMwCxMvCxMv",
"CxIvCxIvCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIvCxIvCxIvCxMvCxMvCxMvCxMwCxMwCxMwCxMwCxMwCxQxCxQxCxQxCxQxCxQxCxQxCxQwCxMwCxMwCxMwCxMwCxMwCxMvCxMvCxMvCxIvCxIv",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIwCxIwCxIwCxIwCxMwCxMwCxMwCxMwCxMwCxMwCxMxCxMxCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxIwCxIwCxIwCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMv",
"CxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMv",
"CxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMv",
"CxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMv",
"CxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMw",
"CxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMw",
"CxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMw",
"CxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQx",
"DBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQx",
"DBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQx",
"DBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQx",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
NULL };


static int hr_b64v(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t hr_b64_len(const char *const *lines)
{
    size_t n = 0;
    int i;
    for (i = 0; lines[i]; i++) n += strlen(lines[i]);
    return n * 3 / 4 + 8;
}

static size_t hr_b64_decode(const char *const *lines, uint8_t *out, size_t cap)
{
    size_t n = 0;
    uint32_t acc = 0;
    int bits = 0, i;
    const char *s;
    for (i = 0; lines[i]; i++)
        for (s = lines[i]; *s; s++) {
            int v = hr_b64v((unsigned char)*s);
            if (v < 0) continue;                       /* '=' u otro caracter: no aporta bits */
            acc = (acc << 6) | (uint32_t)v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                if (n < cap) out[n++] = (uint8_t)(acc >> bits);
                acc &= (1u << bits) - 1u;
            }
        }
    return n;
}

static uint32_t hr_rd16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t hr_rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* 1 = fuentes listas. Todo se valida contra el tamano del bloque: si algo no cuadra, los menus usan el dibujo viejo. */
static int hr_load_faces(void)
{
    size_t cap = hr_b64_len(hr_faces_b64), n, pos = 0;
    int f, i;
    uint8_t *b = (uint8_t *)malloc(cap);
    if (!b) return 0;
    n = hr_b64_decode(hr_faces_b64, b, cap);
    g_hf_blob = b;
    if (n < 1 || b[0] != HF_COUNT) return 0;
    pos = 1;
    for (f = 0; f < HF_COUNT; f++) {
        uint32_t ng, dl;
        HrFace *fc = &g_hf[f];
        if (pos + 8 > n) return 0;
        fc->mid = (int8_t)b[pos]; fc->asc = b[pos + 1];
        ng = hr_rd16(b + pos + 2); dl = hr_rd32(b + pos + 4);
        pos += 8;
        if (pos + (size_t)ng * 11 + dl > n) return 0;
        fc->n = (int)ng;
        fc->g = (HrGlyph *)malloc(sizeof(HrGlyph) * (ng ? ng : 1));
        if (!fc->g) return 0;
        for (i = 0; i < (int)ng; i++) {
            const uint8_t *p = b + pos + (size_t)i * 11;
            fc->g[i].cp = (uint16_t)hr_rd16(p); fc->g[i].adv = p[2]; fc->g[i].xo = (int8_t)p[3]; fc->g[i].yo = (int8_t)p[4];
            fc->g[i].w = p[5]; fc->g[i].h = p[6]; fc->g[i].off = hr_rd32(p + 7);
            if ((size_t)fc->g[i].off + ((size_t)fc->g[i].w * fc->g[i].h + 1) / 2 > dl) return 0;
        }
        pos += (size_t)ng * 11;
        fc->bm = b + pos; fc->bmlen = dl;
        pos += dl;
    }
    return 1;
}

/* ---- primitivas ---- */
static void hr_rect(int x, int y, int w, int h, uint32_t c)
{
    int xx, yy;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > HR_W) w = HR_W - x;
    if (y + h > HR_H) h = HR_H - y;
    if (w <= 0 || h <= 0) return;
    for (yy = y; yy < y + h; yy++) {
        uint32_t *d = &g_hr[yy * HR_W + x];
        for (xx = 0; xx < w; xx++) d[xx] = c;
    }
}

static uint32_t hr_mix(uint32_t dv, uint32_t c, int a)      /* a = 0..255 (cuanto de c) */
{
    uint32_t r, g, b, t;
    t = ((c >> 16) & 255) * (uint32_t)a + ((dv >> 16) & 255) * (uint32_t)(255 - a) + 128; r = (t + (t >> 8)) >> 8;
    t = ((c >> 8) & 255) * (uint32_t)a + ((dv >> 8) & 255) * (uint32_t)(255 - a) + 128;   g = (t + (t >> 8)) >> 8;
    t = (c & 255) * (uint32_t)a + (dv & 255) * (uint32_t)(255 - a) + 128;                 b = (t + (t >> 8)) >> 8;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void hr_rect_a(int x, int y, int w, int h, uint32_t c, int a)
{
    int xx, yy;
    if (a <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > HR_W) w = HR_W - x;
    if (y + h > HR_H) h = HR_H - y;
    if (w <= 0 || h <= 0) return;
    for (yy = y; yy < y + h; yy++) {
        uint32_t *d = &g_hr[yy * HR_W + x];
        for (xx = 0; xx < w; xx++) d[xx] = hr_mix(d[xx], c, a);
    }
}

static void hr_px(int x, int y, uint32_t c)
{
    if (x >= 0 && x < HR_W && y >= 0 && y < HR_H) g_hr[y * HR_W + x] = c;
}

static void hr_line(int x0, int y0, int x1, int y1, int lw, uint32_t c)
{
    int dx, sx, dy, sy, err, e2, h = lw / 2;
    if (y0 == y1) { hr_rect(x0 < x1 ? x0 : x1, y0 - h, (x0 < x1 ? x1 - x0 : x0 - x1) + 1, lw, c); return; }
    if (x0 == x1) { hr_rect(x0 - h, y0 < y1 ? y0 : y1, lw, (y0 < y1 ? y1 - y0 : y0 - y1) + 1, c); return; }
    dx = x1 > x0 ? x1 - x0 : x0 - x1; sx = x0 < x1 ? 1 : -1;
    dy = y1 > y0 ? y0 - y1 : y1 - y0; sy = y0 < y1 ? 1 : -1;
    err = dx + dy;
    for (;;) {
        hr_rect(x0 - h, y0 - h, lw, lw, c);
        if (x0 == x1 && y0 == y1) break;
        e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static uint32_t hr_isqrt(uint32_t v)
{
    uint32_t r = 0, b = 1u << 30;
    while (b > v) b >>= 2;
    while (b) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1;
        b >>= 2;
    }
    return r;
}

/* disco y anillo con borde suave: la distancia al centro se mide en 1/256 de pixel */
static void hr_blend_px(int x, int y, uint32_t c, int a)
{
    if (a <= 0 || x < 0 || x >= HR_W || y < 0 || y >= HR_H) return;
    if (a >= 255) g_hr[y * HR_W + x] = c; else g_hr[y * HR_W + x] = hr_mix(g_hr[y * HR_W + x], c, a);
}

static void hr_disc(int cx, int cy, int r, uint32_t c)
{
    int x, y;
    for (y = cy - r - 1; y <= cy + r + 1; y++)
        for (x = cx - r - 1; x <= cx + r + 1; x++) {
            int d = (int)hr_isqrt((uint32_t)((x - cx) * (x - cx) + (y - cy) * (y - cy)) * 65536u), a = (r * 256 + 128 - d);
            if (a >= 256) a = 255;
            hr_blend_px(x, y, c, a);
        }
}

static void hr_ring(int cx, int cy, int r, int lw, uint32_t c)
{
    int x, y, ri = r - lw;
    for (y = cy - r - 1; y <= cy + r + 1; y++)
        for (x = cx - r - 1; x <= cx + r + 1; x++) {
            int d = (int)hr_isqrt((uint32_t)((x - cx) * (x - cx) + (y - cy) * (y - cy)) * 65536u);
            int ao = r * 256 + 128 - d, ai = d - (ri * 256 - 128), a;
            if (ao > 256) ao = 256;
            if (ai > 256) ai = 256;
            if (ao <= 0 || ai <= 0) continue;
            a = ao * ai / 256;
            hr_blend_px(x, y, c, a > 255 ? 255 : a);
        }
}

static int hr_rr_in(int px, int py, int x0, int y0, int x1, int y1, int r)
{
    int cx, cy, dx, dy;
    if (px < x0 || px > x1 || py < y0 || py > y1) return 0;
    cx = px < x0 + r ? x0 + r : (px > x1 - r ? x1 - r : px);
    cy = py < y0 + r ? y0 + r : (py > y1 - r ? y1 - r : py);
    dx = px - cx; dy = py - cy;
    return dx * dx + dy * dy <= r * r;
}

static void hr_rr_out(int x0, int y0, int x1, int y1, int r, int lw, uint32_t c)
{
    int x, y, ri = r - lw < 0 ? 0 : r - lw;
    for (y = y0; y <= y1; y++)
        for (x = x0; x <= x1; x++)
            if (hr_rr_in(x, y, x0, y0, x1, y1, r) && !hr_rr_in(x, y, x0 + lw, y0 + lw, x1 - lw, y1 - lw, ri)) hr_px(x, y, c);
}

static void hr_rr_fill(int x0, int y0, int x1, int y1, int r, uint32_t c)
{
    int x, y;
    for (y = y0; y <= y1; y++)
        for (x = x0; x <= x1; x++)
            if (hr_rr_in(x, y, x0, y0, x1, y1, r)) hr_px(x, y, c);
}

/* triangulo: dir 0 = apunta arriba, 1 = abajo, 2 = izquierda, 3 = derecha; (cx,cy) = centro, s = tamano */
static void hr_tri(int cx, int cy, int s, int dir, uint32_t c)
{
    int i;
    for (i = 0; i < s; i++) {
        int half = i * s / (2 * s) + (i + 1) / 2;       /* ancho crece de 0 a ~s en s pasos */
        if (dir == 0) hr_rect(cx - half, cy - s / 2 + i, half * 2 + 1, 1, c);
        else if (dir == 1) hr_rect(cx - half, cy + s / 2 - i, half * 2 + 1, 1, c);
        else if (dir == 2) hr_rect(cx - s / 2 + i, cy - half, 1, half * 2 + 1, c);
        else hr_rect(cx + s / 2 - i, cy - half, 1, half * 2 + 1, c);
    }
}

/* ---- texto ---- */
static int hr_u8next(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    int c = s[0];
    if (c == 0) return 0;
    if (c < 0x80) { *ps += 1; return c; }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) { *ps += 2; return ((c & 0x1F) << 6) | (s[1] & 0x3F); }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) { *ps += 3; return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); }
    if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) { *ps += 4; return '?'; }
    *ps += 1;
    return '?';
}

static const HrGlyph *hr_find(const HrFace *f, int cp)
{
    int i;
    for (i = 0; i < f->n; i++) if (f->g[i].cp == cp) return &f->g[i];
    return NULL;
}

/* glifo para cp; si la cara no lo trae prueba la mayuscula y luego '?' */
static const HrGlyph *hr_glyph(const HrFace *f, int cp)
{
    const HrGlyph *g = hr_find(f, cp);
    if (g) return g;
    if ((cp >= 'a' && cp <= 'z') || (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7)) { g = hr_find(f, cp - 32); if (g) return g; }
    if (cp == '_') { g = hr_find(f, '-'); if (g) return g; }
    if (cp == '[') { g = hr_find(f, '('); if (g) return g; }
    if (cp == ']') { g = hr_find(f, ')'); if (g) return g; }
    return hr_find(f, '?');
}

static int hr_tw(int face, const char *s, int sp)
{
    const HrFace *f = &g_hf[face];
    int w = 0, cnt = 0, cp;
    while ((cp = hr_u8next(&s)) != 0) {
        const HrGlyph *g = hr_glyph(f, cp);
        w += (g ? g->adv : 6) + sp;
        cnt++;
    }
    return cnt ? w - sp : 0;
}

/* anc: [0] = 'l' izquierda, 'c' centro, 'r' derecha; [1] = 'm' (y = linea media del texto) o 't' (y = tope: linea del ascendente) */
static void hr_text(int face, int x, int y, const char *s, uint32_t col, const char *anc, int sp)
{
    const HrFace *f = &g_hf[face];
    int base, cp;
    if (anc[0] == 'c') x -= hr_tw(face, s, sp) / 2;
    else if (anc[0] == 'r') x -= hr_tw(face, s, sp);
    base = anc[1] == 't' ? y + f->asc : y + f->mid;
    while ((cp = hr_u8next(&s)) != 0) {
        const HrGlyph *g = hr_glyph(f, cp);
        if (!g) { x += 6 + sp; continue; }
        if (g->w && g->h) {
            const uint8_t *bm = f->bm + g->off;
            int gx = x + g->xo, gy = base + g->yo, r, cc;
            for (r = 0; r < g->h; r++) {
                int py = gy + r;
                if (py < 0 || py >= HR_H) continue;
                for (cc = 0; cc < g->w; cc++) {
                    int px = gx + cc, i = r * g->w + cc, nib, a;
                    if (px < 0 || px >= HR_W) continue;
                    nib = (i & 1) ? (bm[i >> 1] & 15) : (bm[i >> 1] >> 4);
                    if (!nib) continue;
                    a = nib * 17;
                    g_hr[py * HR_W + px] = hr_mix(g_hr[py * HR_W + px], col, a);
                }
            }
        }
        x += g->adv + sp;
    }
}

/* Copia src en dst acortando con "..." para que quepa en maxw pixeles con la cara 'face' */
static void hr_fit(int face, const char *src, int maxw, char *dst, size_t cap)
{
    size_t n = strlen(src), k;
    if (cap == 0) return;
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n); dst[n] = 0;
    if (hr_tw(face, dst, 0) <= maxw) return;
    k = n;
    while (k > 0) {
        k--;
        while (k > 0 && (((unsigned char)dst[k]) & 0xC0) == 0x80) k--;       /* no cortar en medio de un caracter UTF-8 */
        if (k + 4 > cap) continue;
        memcpy(dst, src, k);
        memcpy(dst + k, "...", 4);
        if (hr_tw(face, dst, 0) <= maxw) return;
    }
    snprintf(dst, cap, "...");
}

/* Reparte texto en lineas de hasta maxw pixeles (por palabras). Devuelve cuantas lineas escribio en out[i] (cap caracteres cada una). */
static int hr_wrap(int face, const char *src, int maxw, char out[][64], int maxlines)
{
    int nl = 0;
    char cur[64];
    const char *p = src;
    cur[0] = 0;
    while (*p && nl < maxlines) {
        char word[48];
        int wl = 0;
        char trial[128];
        while (*p == ' ') p++;
        while (*p && *p != ' ' && wl < (int)sizeof word - 1) word[wl++] = *p++;
        word[wl] = 0;
        if (!wl) break;
        if (cur[0]) snprintf(trial, sizeof trial, "%s %s", cur, word); else snprintf(trial, sizeof trial, "%s", word);
        if (hr_tw(face, trial, 0) <= maxw || !cur[0]) snprintf(cur, sizeof cur, "%s", trial);
        else { snprintf(out[nl++], 64, "%s", cur); snprintf(cur, sizeof cur, "%s", word); }
    }
    if (cur[0] && nl < maxlines) snprintf(out[nl++], 64, "%s", cur);
    return nl;
}

/* ---- fondo: cielo (160x90 ampliado), estrellas y montanas ---- */
static uint32_t hr_rng(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }

static void hr_ridge(uint32_t *buf, int y0, int amp, uint32_t col, uint32_t seed)
{
    uint32_t s = seed;
    int px = 0, py = y0 - (int)(hr_rng(&s) % (uint32_t)(amp + 1));
    while (px < HR_W) {
        int nx = px + 40 + (int)(hr_rng(&s) % 51u), ny = y0 - (int)(hr_rng(&s) % (uint32_t)(amp + 1)), x;
        for (x = px; x < nx && x < HR_W; x++) {
            int yy = py + (ny - py) * (x - px) / (nx - px), y;
            if (yy < 0) yy = 0;
            for (y = yy; y < HR_H; y++) buf[y * HR_W + x] = col;
        }
        px = nx; py = ny;
    }
}

static int hr_build_sky(void)
{
    size_t cap = hr_b64_len(hr_sky_b64), n;
    uint8_t *lo = (uint8_t *)malloc(cap);
    static int xi[HR_W], xf[HR_W];
    int x, y, i;
    uint32_t seed = 11;
    if (!lo) return 0;
    n = hr_b64_decode(hr_sky_b64, lo, cap);
    if (n < 160 * 90 * 3) { free(lo); return 0; }
    for (x = 0; x < HR_W; x++) {
        float sx = ((float)x + 0.5f) * 160.0f / (float)HR_W - 0.5f;
        if (sx < 0.0f) sx = 0.0f;
        xi[x] = (int)sx; if (xi[x] > 158) xi[x] = 158;
        xf[x] = (int)((sx - (float)xi[x]) * 256.0f); if (xf[x] > 256) xf[x] = 256;
    }
    for (y = 0; y < HR_H; y++) {
        float sy = ((float)y + 0.5f) * 90.0f / (float)HR_H - 0.5f;
        int iy, fy;
        const uint8_t *r0, *r1;
        if (sy < 0.0f) sy = 0.0f;
        iy = (int)sy; if (iy > 88) iy = 88;
        fy = (int)((sy - (float)iy) * 256.0f); if (fy > 256) fy = 256;
        r0 = lo + (size_t)iy * 160 * 3; r1 = r0 + 160 * 3;
        for (x = 0; x < HR_W; x++) {
            int c, v[3];
            for (c = 0; c < 3; c++) {
                int a = r0[xi[x] * 3 + c] * (256 - xf[x]) + r0[(xi[x] + 1) * 3 + c] * xf[x];
                int b = r1[xi[x] * 3 + c] * (256 - xf[x]) + r1[(xi[x] + 1) * 3 + c] * xf[x];
                v[c] = (a * (256 - fy) + b * fy + 32768) >> 16;
                if (v[c] > 255) v[c] = 255;
            }
            g_hr_sky[y * HR_W + x] = 0xFF000000u | ((uint32_t)v[0] << 16) | ((uint32_t)v[1] << 8) | (uint32_t)v[2];
        }
    }
    free(lo);
    for (i = 0; i < 220; i++) {
        int sx = (int)(hr_rng(&seed) % HR_W), sy = (int)(hr_rng(&seed) % 504), b = 100 + (int)(hr_rng(&seed) % 156);
        g_hr_sky[sy * HR_W + sx] = 0xFF000000u | ((uint32_t)b << 16) | ((uint32_t)b << 8) | 255u;
        if (hr_rng(&seed) % 100 < 6) {
            int k;
            for (k = -3; k <= 3; k++) {
                if (sx + k >= 0 && sx + k < HR_W) g_hr_sky[sy * HR_W + sx + k] = 0xFFD2E1FFu;
                if (sy + k >= 0 && sy + k < HR_H) g_hr_sky[(sy + k) * HR_W + sx] = 0xFFD2E1FFu;
            }
        }
    }
    hr_ridge(g_hr_sky, 640, 50, 0xFF0E1A3Cu, 1u);
    hr_ridge(g_hr_sky, 672, 36, 0xFF060A1Eu, 2u);
    return 1;
}

/* Prepara fuentes y fondo la primera vez. 1 = listo. Si falla, nunca se vuelve a intentar (se usa el dibujo viejo). */
static int hr_prepare(void)
{
    if (g_hr_ready) return 1;
    if (g_hr_fail) return 0;
    if (!hr_load_faces() || !hr_build_sky()) { g_hr_fail = 1; logf_("AVISO: no pude preparar los menus a 1280x720: uso el dibujo de siempre"); return 0; }
    g_hr_ready = 1;
    logf_("menus 1280x720: fuentes y fondo listos");
    return 1;
}

static int hr_platform_ok(void);          /* PS3: render por CPU y pantalla >= 640x360; PC: siempre */
static int hr_usable(void) { return hr_platform_ok() && hr_prepare(); }

static void hr_begin(void)
{
    memcpy(g_hr, g_hr_sky, sizeof g_hr);
    g_hr_on = 1;
}

/* Copia g_hr al buffer de pantalla (dw x dh). A 1280x720 es una copia directa; con otra resolucion se escala sin deformar. */
static void hr_blit_display(uint32_t *dst, int dw, int dh) __attribute__((unused));
static void hr_blit_display(uint32_t *dst, int dw, int dh)
{
    int y;
    if (dw == HR_W && dh == HR_H) { memcpy(dst, g_hr, sizeof g_hr); return; }
    {
        int oh = dh, ow = dh * 16 / 9, ox, x;
        static int cm[2048];
        if (ow > dw) { ow = dw; oh = dw * 9 / 16; }
        if (ow > 2048) ow = 2048;
        ox = (dw - ow) / 2;
        memset(dst, 0, (size_t)dw * (size_t)dh * 4);
        for (x = 0; x < ow; x++) cm[x] = x * HR_W / ow;
        for (y = 0; y < oh; y++) {
            const uint32_t *src = &g_hr[(y * HR_H / oh) * HR_W];
            uint32_t *d = dst + (size_t)(y + (dh - oh) / 2) * dw + ox;
            for (x = 0; x < ow; x++) d[x] = src[cm[x]];
        }
    }
}

/* ---- elementos de interfaz ---- */
static void hr_glow(int x, int y, int w, int h, uint32_t col)
{
    int k;
    for (k = 22; k >= 1; k--) {
        int a = 72 * (22 - k) * (22 - k) / (22 * 22);
        hr_rect_a(x - k, y - k, w + 2 * k, 1, col, a);                 /* arriba */
        hr_rect_a(x - k, y + h + k - 1, w + 2 * k, 1, col, a);         /* abajo */
        hr_rect_a(x - k, y - k + 1, 1, h + 2 * k - 2, col, a);         /* izquierda */
        hr_rect_a(x + w + k - 1, y - k + 1, 1, h + 2 * k - 2, col, a); /* derecha */
    }
}

/* tarjeta con dos esquinas cortadas (arriba a la izquierda y abajo a la derecha) */
static void hr_card(int x, int y, int w, int h, int c, int sel)
{
    uint32_t fill = sel ? HC_SEL : HC_CARD, line = sel ? HC_CY : HC_LINE;
    int lw = sel ? 3 : 2, dy;
    if (sel) {
        hr_glow(x, y, w, h, HC_CY);
        for (dy = 0; dy < c; dy++) {                      /* las esquinas cortadas tambien reciben el brillo */
            hr_rect_a(x, y + dy, c - dy, 1, HC_CY, 46);
            hr_rect_a(x + w - (c - dy) + 0, y + h - dy, c - dy, 1, HC_CY, 46);
        }
    }
    for (dy = 0; dy < h; dy++) {
        int xl = x + (dy < c ? c - dy : 0), xr = x + w - (dy > h - c ? dy - (h - c) : 0);
        hr_rect(xl, y + dy, xr - xl, 1, fill);
    }
    hr_line(x + c, y, x + w, y, lw, line);
    hr_line(x + w, y, x + w, y + h - c, lw, line);
    hr_line(x + w, y + h - c, x + w - c, y + h, lw, line);
    hr_line(x + w - c, y + h, x, y + h, lw, line);
    hr_line(x, y + h, x, y + c, lw, line);
    hr_line(x, y + c, x + c, y, lw, line);
}

typedef struct { int kind; const char *label; } HrBtn;     /* kind: 0 = X (azul), 1 = O (rojo), 2 = START, 3 = CUADRADO, 4 = TRIANGULO, 5 = R1 */

static void hr_btns(const HrBtn *b, int n, const char *hint)
{
    int i, x = 140;
    for (i = 0; i < n; i++) {
        int tx;
        if (b[i].kind == 5) {                                   /* v0.3.7: R1 */
            hr_rr_fill(x - 12, 660, x + 32, 692, 16, 0xFFFFFFFFu);
            hr_rr_fill(x - 10, 662, x + 30, 690, 14, 0xFF3C4678u);
            hr_text(HF_OM13, x + 10, 676, "R1", HC_WHITE, "cm", 0);
            tx = x + 46;
        } else if (b[i].kind == 2) {
            hr_rr_fill(x - 12, 660, x + 54, 692, 16, 0xFFFFFFFFu);
            hr_rr_fill(x - 10, 662, x + 52, 690, 14, 0xFF3C4678u);
            hr_text(HF_OM13, x + 21, 676, "START", HC_WHITE, "cm", 0);
            tx = x + 68;
        } else {
            hr_disc(x, 676, 17, HC_WHITE);
            hr_disc(x, 676, 15, b[i].kind == 0 ? HC_BX : b[i].kind == 1 ? HC_BO : b[i].kind == 3 ? 0xFFC8559Bu : 0xFF2E9E78u);
            if (b[i].kind == 0) { hr_line(x - 6, 670, x + 6, 682, 3, HC_WHITE); hr_line(x - 6, 682, x + 6, 670, 3, HC_WHITE); }   /* X */
            else if (b[i].kind == 3) {                                                                                         /* cuadrado */
                hr_line(x - 7, 669, x + 7, 669, 3, HC_WHITE); hr_line(x + 7, 669, x + 7, 683, 3, HC_WHITE);
                hr_line(x + 7, 683, x - 7, 683, 3, HC_WHITE); hr_line(x - 7, 683, x - 7, 669, 3, HC_WHITE);
            } else if (b[i].kind == 4) {                                                                                       /* triangulo */
                hr_line(x, 667, x + 8, 682, 3, HC_WHITE); hr_line(x + 8, 682, x - 8, 682, 3, HC_WHITE); hr_line(x - 8, 682, x, 667, 3, HC_WHITE);
            }
            else hr_ring(x, 676, 8, 3, HC_WHITE);                                                                              /* O redonda */
            tx = x + 28;
        }
        hr_text(HF_OM16, tx, 676, b[i].label, HC_SIL, "lm", 0);
        x = tx + hr_tw(HF_OM16, b[i].label, 0) + 70;
    }
    if (hint && hint[0]) hr_text(HF_MS13, x, 676, hint, HC_DIM, "lm", 0);
    hr_text(HF_OM14, 1160, 676, "V0.2", HC_DIM, "rm", 0);
}

/* encabezado de las pantallas internas: titulo grande con subrayado celeste, subtitulo y marca arriba a la derecha */
static void hr_head(const char *title, const char *sub)
{
    int tw = hr_tw(HF_H1, title, 0);
    hr_text(HF_H1, 120, 64, title, HC_SIL, "lm", 0);
    hr_line(120, 98, 120 + tw, 98, 3, HC_CY);
    if (sub && sub[0]) hr_text(HF_MS15, 120, 122, sub, HC_DIM, "lm", 0);
    hr_text(HF_OB19, 1160, 64, "MEGAGENESIS", HC_SIL, "rm", 0);
}

/* logo centrado MEGA + GENESIS con las dos rayas celestes */
static void hr_logo(int ytop)
{
    int w = hr_tw(HF_LOGO, "MEGAGENESIS", 7), x0 = 640 - w / 2, x = x0, i;
    const char *p = "MEGAGENESIS";
    char ch[2];
    ch[1] = 0;
    for (i = 0; p[i]; i++) {
        ch[0] = p[i];
        hr_text(HF_LOGO, x, ytop, ch, i < 4 ? HC_SIL : HC_CY, "lt", 0);
        x += hr_tw(HF_LOGO, ch, 0) + 7;
    }
    hr_line(x0 - 60, ytop + 40, x0 - 10, ytop + 40, 2, HC_CY);
    hr_line(x0 + w + 10, ytop + 40, x0 + w + 60, ytop + 40, 2, HC_CY);
}

/* iconos de las tarjetas del menu principal */
enum { HI_CART, HI_PLUS, HI_LINK, HI_PAD, HI_FOUR, HI_GEAR };
static void hr_icon(int kind, int cx, int cy, uint32_t c)
{
    int k;
    switch (kind) {
    case HI_CART:
        hr_rr_out(cx - 26, cy - 30, cx + 26, cy + 30, 8, 4, c);
        hr_rr_out(cx - 16, cy - 20, cx + 16, cy + 2, 0, 3, c);
        hr_rect(cx - 14, cy + 14, 29, 9, c);
        break;
    case HI_PLUS:
        hr_ring(cx, cy, 30, 4, c);
        hr_line(cx - 14, cy, cx + 14, cy, 4, c);
        hr_line(cx, cy - 14, cx, cy + 14, 4, c);
        break;
    case HI_LINK:
        hr_rr_out(cx - 34, cy - 14, cx + 6, cy + 14, 14, 4, c);
        hr_rr_out(cx - 6, cy - 14, cx + 34, cy + 14, 14, 4, c);
        break;
    case HI_PAD:
        hr_rr_out(cx - 34, cy - 18, cx + 34, cy + 20, 16, 4, c);
        hr_line(cx - 20, cy, cx - 8, cy, 4, c);
        hr_line(cx - 14, cy - 6, cx - 14, cy + 6, 4, c);
        hr_disc(cx + 12, cy, 4, c);
        hr_disc(cx + 24, cy - 6, 4, c);
        break;
    case HI_FOUR:
        hr_ring(cx - 18, cy - 18, 9, 4, c); hr_ring(cx + 18, cy - 18, 9, 4, c);
        hr_ring(cx - 18, cy + 18, 9, 4, c); hr_ring(cx + 18, cy + 18, 9, 4, c);
        break;
    default:
        hr_ring(cx, cy, 14, 4, c);
        for (k = 0; k < 8; k++) {
            static const int dxs[8] = { 10, 7, 0, -7, -10, -7, 0, 7 }, dys[8] = { 0, 7, 10, 7, 0, -7, -10, -7 };
            hr_line(cx + dxs[k] * 22 / 10, cy + dys[k] * 22 / 10, cx + dxs[k] * 32 / 10, cy + dys[k] * 32 / 10, 6, c);
        }
        hr_ring(cx, cy, 24, 4, c);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Plataforma: video, mando                                            */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Audio (v1.5)                                                        */
/* El nucleo entrega PCM de 16 bits estereo. Se re-muestrea a 48 kHz con un ajuste fino de   */
/* velocidad (maximo +-1 %) para seguir el reloj de la consola, y se escribe en el anillo de */
/* bloques de libaudio. Ninguna espera es bloqueante: si algo falla, el juego sigue sin sonido. */
/* ------------------------------------------------------------------ */
#define AU_BLK       256            /* muestras por bloque (AUDIO_BLOCK_SAMPLES) */
#define AU_NBLK      32             /* bloques del anillo (AUDIO_BLOCK_32, ~170 ms) */
#define AU_TARGET    8              /* bloques por delante que intento mantener (~43 ms) */
#define AU_PRIME     6              /* tras un corte, relleno con silencio hasta este nivel */
#define AU_URGENT    2              /* si no hay audio, mantengo al menos esto con silencio */
#define AU_QCAP      8192           /* cola de entrada (cuadros estereo) */
#define AU_OUT_RATE  48000.0
#define AU_FILL_T    (AU_TARGET * AU_BLK + 800.0)

static int      g_au_on;                    /* 1 = audio activo */
static double   g_au_inrate = 48000.0;      /* frecuencia que entrega el nucleo */
static int16_t  g_aq[AU_QCAP * 2];
static unsigned g_aq_head, g_aq_cnt;        /* cola circular de entrada (cuadros) */
static double   g_aq_pos;                   /* posicion fraccionaria respecto a head */
static float    g_au_ll, g_au_lr;           /* ultima muestra emitida (para el fundido a silencio) */
static int      g_au_queued;                /* bloques escritos por delante de la lectura */
static int      g_au_reprime;
static uint32_t g_au_lastrd, g_au_lastpush, g_au_lastpump, g_au_logt;
static uint32_t g_au_blocks, g_au_under, g_au_drop;
static double   g_au_step_s = 1.0;          /* paso suavizado */

#ifdef NESNET_PS3
static u32  g_au_port;
static audioPortConfig g_au_cfg;
static sys_event_queue_t g_au_q;
static sys_ipc_key_t g_au_key;
static int  g_au_init, g_au_portok, g_au_qok, g_au_started;

static uint32_t au_hw_readidx(void) { return (uint32_t)(*(volatile u64 *)(uintptr_t)g_au_cfg.readIndex); }
static float *au_hw_block(uint32_t i) { return (float *)(uintptr_t)g_au_cfg.audioDataStart + (size_t)i * AU_BLK * 2; }
static void au_hw_poll(void) { if (g_au_qok) sysEventQueueDrain(g_au_q); }

static void au_close(void)
{
    g_au_on = 0;
    if (g_au_started) { audioPortStop(g_au_port); g_au_started = 0; }
    if (g_au_qok) { audioRemoveNotifyEventQueue(g_au_key); sysEventQueueDestroy(g_au_q, 0); g_au_qok = 0; }
    if (g_au_portok) { audioPortClose(g_au_port); g_au_portok = 0; }
    if (g_au_init) { audioQuit(); g_au_init = 0; }
}
#else
static uint32_t au_hw_readidx(void) { return 0; }
static float *au_hw_block(uint32_t i) { static float b[AU_BLK * 2]; (void)i; return b; }
static void au_hw_poll(void) {}
static void au_close(void) {}
#endif

/* AUDIO-GENERIC-BEGIN */
static int      g_volume = 100;        /* v1.9: volumen 0..100 (100 = igual que siempre) */
static void au_reset(void)
{
    g_aq_head = 0; g_aq_cnt = 0; g_aq_pos = 0.0;
}

/* Recibe PCM del nucleo (se llama desde retro_run) */
static void au_push(const int16_t *d, size_t frames)
{
    size_t i;
    if (!g_au_on || !frames) return;
    g_au_lastpush = now_ms();
    if (frames > AU_QCAP) { d += (frames - AU_QCAP) * 2; frames = AU_QCAP; }
    if (g_aq_cnt + frames > AU_QCAP) {              /* la cola se llena: descarto lo mas viejo */
        unsigned over = (unsigned)(g_aq_cnt + frames - AU_QCAP);
        if (over > g_aq_cnt) over = g_aq_cnt;
        g_aq_head = (g_aq_head + over) % AU_QCAP;
        g_aq_cnt -= over;
        g_aq_pos -= (double)over;
        if (g_aq_pos < 0.0) g_aq_pos = 0.0;
        g_au_drop++;
    }
    for (i = 0; i < frames; i++) {
        unsigned w = (g_aq_head + g_aq_cnt) % AU_QCAP;
        if (g_volume >= 100) {                      /* volumen normal: las muestras pasan sin tocarse (igual que antes) */
            g_aq[w * 2]     = d[i * 2];
            g_aq[w * 2 + 1] = d[i * 2 + 1];
        } else {                                    /* v1.9: volumen bajado desde OPCIONES > SONIDO */
            g_aq[w * 2]     = (int16_t)((int)d[i * 2]     * g_volume / 100);
            g_aq[w * 2 + 1] = (int16_t)((int)d[i * 2 + 1] * g_volume / 100);
        }
        g_aq_cnt++;
    }
}

/* Paso de lectura de la entrada por cada muestra de salida: nominal +- 1 %, segun cuanto audio
 * hay acumulado (en la cola de salida + en la de entrada) respecto al objetivo. */
static double au_calc_step(void)
{
    double base = g_au_inrate / AU_OUT_RATE;
    double fill = (double)g_au_queued * AU_BLK + (double)g_aq_cnt / base;
    double e = (fill - AU_FILL_T) / AU_FILL_T;
    double s;
    if (e > 1.0) e = 1.0; else if (e < -1.0) e = -1.0;
    s = base * (1.0 + 0.01 * e);
    g_au_step_s += 0.05 * (s - g_au_step_s);
    if (g_au_step_s > base * 1.01) g_au_step_s = base * 1.01;
    if (g_au_step_s < base * 0.99) g_au_step_s = base * 0.99;
    return g_au_step_s;
}

static void au_silence_block(float *o)
{
    int i;
    for (i = 0; i < AU_BLK; i++) {
        g_au_ll *= 0.995f; g_au_lr *= 0.995f;
        if (g_au_ll > -1e-6f && g_au_ll < 1e-6f) g_au_ll = 0.0f;
        if (g_au_lr > -1e-6f && g_au_lr < 1e-6f) g_au_lr = 0.0f;
        o[i * 2] = g_au_ll; o[i * 2 + 1] = g_au_lr;
    }
}

/* Un bloque real: interpolacion lineal entre muestras de entrada. El que llama garantiza que
 * hay suficiente entrada (au_need). */
static int au_need(double step) { return (int)(g_aq_pos + AU_BLK * step) + 2; }

static void au_real_block(float *o, double step)
{
    int i, n;
    for (i = 0; i < AU_BLK; i++) {
        int k = (int)g_aq_pos;
        double fr = g_aq_pos - (double)k;
        unsigned a = (g_aq_head + (unsigned)k) % AU_QCAP, b = (g_aq_head + (unsigned)k + 1) % AU_QCAP;
        double l = (double)g_aq[a * 2]     + ((double)g_aq[b * 2]     - (double)g_aq[a * 2])     * fr;
        double r = (double)g_aq[a * 2 + 1] + ((double)g_aq[b * 2 + 1] - (double)g_aq[a * 2 + 1]) * fr;
        g_au_ll = (float)(l / 32768.0); g_au_lr = (float)(r / 32768.0);
        o[i * 2] = g_au_ll; o[i * 2 + 1] = g_au_lr;
        g_aq_pos += step;
    }
    n = (int)g_aq_pos;
    if (n > (int)g_aq_cnt) n = (int)g_aq_cnt;
    g_aq_head = (g_aq_head + (unsigned)n) % AU_QCAP;
    g_aq_cnt -= (unsigned)n;
    g_aq_pos -= (double)n;
    if (g_aq_pos < 0.0) g_aq_pos = 0.0;
}

/* Se llama muy seguido (desde pump()): repone bloques en el anillo segun avance el reloj de audio */
static void au_pump(void)
{
    uint32_t rd, now;
    int d, idle, guard = 0;
    double step;
    if (!g_au_on) return;
    now = now_ms();
    idle = (uint32_t)(now - g_au_lastpush) > 500;
    au_hw_poll();
    if (g_au_lastpump && (uint32_t)(now - g_au_lastpump) > 120) {
        /* el programa estuvo detenido: el anillo pudo dar la vuelta; lo dejo en silencio y empiezo de nuevo */
        int j;
        for (j = 0; j < AU_NBLK; j++) memset(au_hw_block((uint32_t)j), 0, AU_BLK * 2 * sizeof(float));
        g_au_queued = 0; g_au_reprime = 1;
        g_au_lastrd = au_hw_readidx() % AU_NBLK;
        if (!idle) g_au_under++;
    }
    g_au_lastpump = now;
    rd = au_hw_readidx() % AU_NBLK;
    d = (int)((rd + AU_NBLK - g_au_lastrd) % AU_NBLK);
    if (d > 0) {
        int j;
        for (j = 0; j < d; j++) memset(au_hw_block((g_au_lastrd + (uint32_t)j) % AU_NBLK), 0, AU_BLK * 2 * sizeof(float));
        if (d > g_au_queued) { if (!idle) { g_au_under++; g_au_reprime = 1; } g_au_queued = 0; }
        else g_au_queued -= d;
        g_au_lastrd = rd;
    }
    step = au_calc_step();
    while (g_au_queued < AU_TARGET && guard++ < AU_NBLK) {
        float *o = au_hw_block((rd + 1 + (uint32_t)g_au_queued) % AU_NBLK);
        if (g_au_reprime && g_au_queued < AU_PRIME) {
            au_silence_block(o);
            if (g_au_queued + 1 >= AU_PRIME) g_au_reprime = 0;
        } else if ((int)g_aq_cnt >= au_need(step)) {
            au_real_block(o, step);
            g_au_blocks++;
        } else if (g_au_queued < AU_URGENT) {
            au_silence_block(o);
        } else break;
        g_au_queued++;
    }
    if (!idle && (uint32_t)(now - g_au_logt) >= 2000) {
        g_au_logt = now;
        logf_("audio: bloques=%u cortes=%u descartes=%u cola=%d entrada=%u paso=%d/10000",
              (unsigned)g_au_blocks, (unsigned)g_au_under, (unsigned)g_au_drop,
              g_au_queued, (unsigned)g_aq_cnt, (int)(step * 10000.0));
    }
}
/* AUDIO-GENERIC-END */

#ifdef NESNET_PS3
static void au_open(void)
{
    audioPortParam pr;
    s32 r;
    g_au_on = 0;
    if (!g_cfg.audio) { logf_("audio: apagado (audio=off o R2 al abrir)"); return; }
    logf_("audio: llamando a audioInit...");
    r = audioInit();
    logf_("audio: audioInit=%08x", (unsigned)r);
    if (r != 0) return;
    g_au_init = 1;
    memset(&pr, 0, sizeof pr);
    pr.numChannels = AUDIO_PORT_2CH;
    pr.numBlocks   = AUDIO_BLOCK_32;
    pr.attrib      = AUDIO_PORT_INITLEVEL;
    pr.level       = 1.0f;
    logf_("audio: llamando a audioPortOpen...");
    r = audioPortOpen(&pr, &g_au_port);
    logf_("audio: audioPortOpen=%08x puerto=%u", (unsigned)r, (unsigned)g_au_port);
    if (r != 0) { au_close(); return; }
    g_au_portok = 1;
    r = audioGetPortConfig(g_au_port, &g_au_cfg);
    logf_("audio: config=%08x bloques=%u canales=%u indice=%08x datos=%08x", (unsigned)r,
          (unsigned)g_au_cfg.numBlocks, (unsigned)g_au_cfg.channelCount,
          (unsigned)g_au_cfg.readIndex, (unsigned)g_au_cfg.audioDataStart);
    if (r != 0 || g_au_cfg.numBlocks != AU_NBLK || g_au_cfg.channelCount != 2 ||
        !g_au_cfg.readIndex || !g_au_cfg.audioDataStart) {
        logf_("AVISO: el puerto de audio no tiene el formato esperado; sigo sin sonido");
        au_close(); return;
    }
    r = audioCreateNotifyEventQueue(&g_au_q, &g_au_key);
    logf_("audio: cola de eventos=%08x", (unsigned)r);
    if (r == 0) {
        g_au_qok = 1;
        r = audioSetNotifyEventQueue(g_au_key);
        logf_("audio: audioSetNotifyEventQueue=%08x", (unsigned)r);
        sysEventQueueDrain(g_au_q);
    } else {
        logf_("AVISO: sin cola de eventos de audio; sigo leyendo el indice directamente");
    }
    { int i; for (i = 0; i < AU_NBLK; i++) memset(au_hw_block((uint32_t)i), 0, AU_BLK * 2 * sizeof(float)); }
    g_au_lastrd = au_hw_readidx() % AU_NBLK;
    g_au_queued = 0; g_au_reprime = 1; g_au_lastpush = 0; g_au_lastpump = 0;
    logf_("audio: llamando a audioPortStart...");
    r = audioPortStart(g_au_port);
    logf_("audio: audioPortStart=%08x", (unsigned)r);
    if (r != 0) { au_close(); return; }
    g_au_started = 1;
    g_au_on = 1;
    logf_("audio: listo (anillo de %d bloques)", AU_NBLK);
}
#else
static void au_open(void) {}
#endif

/* v1.8.1: palanca izquierda como cruz. Los ejes van de 0 a 255 con el centro cerca de 128. La zona muerta es
 * amplia (50 de 128) para que un stick flojo o con deriva no mande movimientos sueltos. Funcion pura: se
 * puede probar en PC. Devuelve -1 (izq/arriba), 0 (centro) o +1 (der/abajo) para cada eje. */
#define STICK_DEAD 50
static int stick_axis(unsigned v)
{
    if (v < 128u - STICK_DEAD) return -1;
    if (v > 128u + STICK_DEAD) return 1;
    return 0;
}
static uint16_t stick_nes_bits(unsigned h, unsigned v)
{
    uint16_t b = 0;
    int ax = stick_axis(h), ay = stick_axis(v);
    if (ax < 0) b |= NB_LEFT;
    if (ax > 0) b |= NB_RIGHT;
    if (ay < 0) b |= NB_UP;
    if (ay > 0) b |= NB_DOWN;
    return b;
}

/* ------------------------------------------------------------------ */
/* v1.8.2: OPCIONES - mapeo de botones, turbo y pantalla               */
/* Todo esto es LOCAL. Por la red sigue viajando el estado de los botones del NES (el mensaje no cambia),   */
/* asi que el mapeo de cada jugador no hace falta enviarlo: cada consola traduce sus propios botones antes. */
/* Las funciones de esta seccion son puras (no tocan la PS3), asi que se prueban tal cual en PC.             */
/* ------------------------------------------------------------------ */
enum { PB_CROSS, PB_CIRCLE, PB_SQUARE, PB_TRIANGLE, PB_L1, PB_R1, PB_L2, PB_R2, PB_L3, PB_R3, PB_START, PB_SELECT, PB_COUNT };
#define PB_BIT(b) (1u << (b))

static int      g_screen;              /* 0 = original (pixeles cuadrados), 1 = 4:3 real, 2 = 16:9 estirada */
/* v0.2.6: la opcion de pantalla (g_screen) es solo para la imagen del JUEGO. Todos los menus y avisos (todo lo que se dibuja
 * fuera de una partida) se muestran siempre con MENU_SCREEN, asi no cambian de tamano al mover ORIGINAL / 4:3 / 16:9.
 * g_ingame = 1 solo mientras corre session_loop (el menu de R2 sobre la imagen del juego cuenta como juego). */
#define MENU_SCREEN 2                  /* 2 = 16:9 a pantalla completa (1 = 4:3 centrado, 0 = original) */
static int      g_ingame;
static int      g_netinfo;             /* info de red en partida: 0 = solo al inicio, 1 = siempre, 2 = no */
static char     g_last_rom[ROM_NAMELEN];   /* nombre del archivo de la ultima ROM elegida */
static char     g_last_code[16];           /* v0.2.5.1: ultimo codigo de sala escrito al UNIRSE (10 digitos, o vacio) */

/* Mapeo fijo (v0.1): X = B, CUADRADO = Y, O = A, TRIANGULO = X, L1/L2 = L (v0.3.5: L2 del mando 1 = captura), R1 = R, R2 = R (menos en el mando 1, donde R2 queda
 * sin funcion; el menu se abre con R3), SELECT y START. Las direcciones (cruz y palanca) ya vienen calculadas en 'dirs'. */
static uint16_t snes_bits(uint32_t btns, uint16_t dirs, int port)
{
    uint16_t b = (uint16_t)(dirs & (NB_UP | NB_DOWN | NB_LEFT | NB_RIGHT));
    if (btns & PB_BIT(PB_CROSS))    b |= NB_B;
    if (btns & PB_BIT(PB_SQUARE))   b |= NB_Y;
    if (btns & PB_BIT(PB_CIRCLE))   b |= NB_A;
    if (btns & PB_BIT(PB_TRIANGLE)) b |= NB_X;
    if (btns & PB_BIT(PB_L1)) b |= NB_L;
    if ((btns & PB_BIT(PB_L2)) && port != 0) b |= NB_L;   /* v0.3.5: en el mando 1, L2 = captura de pantalla */
    if (btns & PB_BIT(PB_R1))       b |= NB_R;
    if ((btns & PB_BIT(PB_R2)) && port != 0) b |= NB_R;
    if (btns & PB_BIT(PB_SELECT))   b |= NB_SEL;
    if (btns & PB_BIT(PB_START))    b |= NB_START;
    if ((b & NB_UP) && (b & NB_DOWN))    b &= (uint16_t)~NB_DOWN;
    if ((b & NB_LEFT) && (b & NB_RIGHT)) b &= (uint16_t)~NB_RIGHT;
    return b;
}

/* Pantalla: ancho de salida (en pixeles de la TV) para un alto de salida 'oh'.
 *   0 original  = SCR_W * z  (pixeles cuadrados, 768x720 en 720p: lo de siempre)
 *   1 4:3 real  = oh * 4 / 3 (960x720 en 720p: columnas repetidas 3 o 4 veces, el 3,75 no es entero)
 *   2 16:9      = oh * 16 / 9 (1280x720 en 720p: cada columna x5 y cada fila x3, todo entero) */
#define COLMAP_MAX 2048
/* v0.1 Sega: la imagen del nucleo (320x224, 256x192, 160x144...) se centra en el lienzo de 320x240, rodeada de negro. Para que se vea
 * GRANDE, al dibujar en la pantalla solo se toma ese rectangulo (g_vx,g_vy,g_vw,g_vh, lo fija video_cb) y se escala hasta llenar el alto.
 * El lienzo y su huella (online) no cambian: esto solo ocurre al dibujar en la TV. g_vis_use = 1 solo al dibujar un cuadro de juego. */
static int g_vx = 0, g_vy = 0, g_vw = SCR_W, g_vh = SCR_H;
static int g_vis_use;
static void vis_geom(int mode, int dw, int dh, int vw, int vh, int *pw, int *ph)
{
    int ow, oh = dh;
    if (mode == 1) ow = oh * 4 / 3;
    else if (mode == 2) ow = oh * 16 / 9;
    else ow = vw * oh / vh;                                   /* ORIGINAL: pixeles cuadrados, llena el alto */
    if (ow > dw || ow > COLMAP_MAX) { ow = dw < COLMAP_MAX ? dw : COLMAP_MAX; if (mode == 0) oh = vh * ow / vw; }
    if (oh < 1) oh = 1;
    *pw = ow; *ph = oh;
}
static const char *const screen_names[3] = { "ORIGINAL", "4:3 REAL", "16:9 ESTIRADA" };
static int screen_out_w(int mode, int dw, int oh, int z)
{
    int w;
    if (mode == 1) w = oh * 4 / 3;
    else if (mode == 2) w = oh * 16 / 9;
    else w = SCR_W * z;
    if (w > dw) w = dw;
    if (w > COLMAP_MAX) w = COLMAP_MAX;
    return w;
}

/* Dibuja el lienzo 256x240 en el buffer de pantalla 'base' (dw x dh, ARGB) centrado, escalado segun 'mode' (vertical entero z).
 * Cada 4 cuadros, DE CADA BUFFER, borra lo que queda fuera de la imagen (residuo del XMB / modo anterior); la imagen se repinta siempre.
 * fcnt = contador de cuadros de ese buffer. Version unica para la PS3 y para las pruebas de PC. */
/* v0.3.7: rellena una zona fuera de la imagen del juego: con el fondo del menu (cielo) si la pantalla es 1280x720 y el fondo ya esta
 * armado; si no, negro como antes. Solo toca el buffer de pantalla, nada del juego ni de la red. */
static void canvas_bar(uint32_t *base, int dw, int dh, int x0, int y0, int w, int h)
{
    int y;
    if (w <= 0 || h <= 0) return;
    if (g_hr_ready && dw == HR_W && dh == HR_H) {
        for (y = y0; y < y0 + h; y++) memcpy(base + (size_t)y * dw + x0, g_hr_sky + (size_t)y * HR_W + x0, (size_t)w * 4);
    } else {
        for (y = y0; y < y0 + h; y++) memset(base + (size_t)y * dw + x0, 0, (size_t)w * 4);
    }
}

static void canvas_blit_cpu(uint32_t *base, int dw, int dh, int mode, int z, const uint32_t *fb, unsigned *fcnt)
{
    static uint32_t row[COLMAP_MAX];
    static int cm[COLMAP_MAX];
    static int l_ow = -1, l_vx = -1, l_vw = -1;
    int vx = 0, vy = 0, vw = SCR_W, vh = SCR_H, ow, oh, ox, oy, x, y, last = -1;
    uint32_t *dst;
    (void)z;
    if (g_vis_use) { vx = g_vx; vy = g_vy; vw = g_vw; vh = g_vh; }
    vis_geom(mode, dw, dh, vw, vh, &ow, &oh);
    ox = (dw - ow) / 2; oy = (dh - oh) / 2;
    if (ow < 1 || ox < 0 || oy < 0 || oy + oh > dh) return;
    if (ow != l_ow || vx != l_vx || vw != l_vw) { for (x = 0; x < ow; x++) cm[x] = vx + x * vw / ow; l_ow = ow; l_vx = vx; l_vw = vw; }
    if (((*fcnt)++ & 3) == 0) {
        int below = dh - oy - oh;
        if (oy > 0) canvas_bar(base, dw, dh, 0, 0, dw, oy);
        if (below > 0) canvas_bar(base, dw, dh, 0, oy + oh, dw, below);
        if (ox > 0) {
            int right = dw - ox - ow;
            canvas_bar(base, dw, dh, 0, oy, ox, oh);
            if (right > 0) canvas_bar(base, dw, dh, ox + ow, oy, right, oh);
        }
    }
    dst = base + (size_t)oy * dw + ox;
    for (y = 0; y < oh; y++, dst += dw) {
        int sy = vy + y * vh / oh;
        if (sy != last) { const uint32_t *s = fb + sy * SCR_W; for (x = 0; x < ow; x++) row[x] = s[cm[x]]; last = sy; }
        memcpy(dst, row, (size_t)ow * 4);
    }
}

/* Guardado de las opciones: USRDIR/opciones.txt (aparte de config.txt, que el instalador puede reemplazar) */
static void opts_defaults(void)
{
    g_screen = 0;
    g_volume = 100;
    g_netinfo = 0;
    g_last_rom[0] = 0;
    g_last_code[0] = 0;
}

static void opts_save(void)
{
    char path[300], tmp[300];
    FILE *f;
    snprintf(path, sizeof path, "%s/opciones.txt", g_dir);
    snprintf(tmp, sizeof tmp, "%s/opciones.tmp", g_dir);
    f = fopen(tmp, "w");
    if (!f) { logf_("AVISO: no pude guardar opciones.txt"); return; }
    fprintf(f, "# MegaGenesis - opciones (las cambia el menu OPCIONES)\n");
    fprintf(f, "screen=%d\n", g_screen);
    fprintf(f, "volume=%d\n", g_volume);
    fprintf(f, "netinfo=%d\n", g_netinfo);
    if (g_last_rom[0]) fprintf(f, "rom=%s\n", g_last_rom);
    if (g_last_code[0]) fprintf(f, "code=%s\n", g_last_code);
    fclose(f);
    remove(path);
    if (rename(tmp, path) != 0) logf_("AVISO: no pude renombrar opciones.tmp");
}

static void opts_load(void)
{
    char path[300], line[200];
    FILE *f;
    opts_defaults();
    snprintf(path, sizeof path, "%s/opciones.txt", g_dir);
    f = fopen(path, "r");
    if (!f) { logf_("sin opciones.txt: valores por defecto"); return; }
    while (fgets(line, sizeof line, f)) {
        int v0;
        if (line[0] == '#') continue;
        if (sscanf(line, "screen=%d", &v0) == 1) {
            if (v0 >= 0 && v0 <= 2) g_screen = v0;
        } else if (sscanf(line, "volume=%d", &v0) == 1) {
            if (v0 >= 0 && v0 <= 100) g_volume = v0;
        } else if (sscanf(line, "netinfo=%d", &v0) == 1) {
            if (v0 >= 0 && v0 <= 2) g_netinfo = v0;
        } else if (!strncmp(line, "rom=", 4)) {
            size_t n = strlen(line + 4);
            while (n > 0 && (line[4 + n - 1] == '\n' || line[4 + n - 1] == '\r')) n--;
            if (n > 0 && n < ROM_NAMELEN && !memchr(line + 4, '/', n) && line[4] != '.') { memcpy(g_last_rom, line + 4, n); g_last_rom[n] = 0; }
        } else if (!strncmp(line, "code=", 5)) {
            /* v0.2.5.1: solo se acepta si son exactamente 10 digitos */
            size_t n = strlen(line + 5), k;
            int okc;
            while (n > 0 && (line[5 + n - 1] == '\n' || line[5 + n - 1] == '\r')) n--;
            okc = (n == 10);
            for (k = 0; okc && k < n; k++) if (line[5 + k] < '0' || line[5 + k] > '9') okc = 0;
            if (okc) { memcpy(g_last_code, line + 5, 10); g_last_code[10] = 0; }
        }
    }
    fclose(f);
    logf_("opciones: pantalla=%d volumen=%d info_red=%d", g_screen, g_volume, g_netinfo);
    if (g_last_rom[0]) logf_("opciones: ultima ROM = %s", g_last_rom);
}

#ifdef NESNET_PS3

#define CB_SIZE   0x100000
#define HOST_SIZE (32 * 1024 * 1024)
#define GCM_LABEL_INDEX 255
#define LABEL_TEX0      253          /* 253 y 254: una por textura */

static gcmContextData *g_ctx;
static u32 g_dw, g_dh, g_pitch, g_off[2], g_dpitch, g_doff;
static int hr_platform_ok(void) { return g_cfg.render && g_dw >= 640 && g_dh >= 360; }   /* v0.3.0: menus a 1280x720 solo con render por CPU */
static u32 g_cur, g_first = 1, g_label = 1;
static u32 *g_cbuf[2], *g_dbuf;
static u32 *g_tex[2];
static u32  g_texoff[2];
static int  g_texsel;
static u32  g_texval[2];
static int  g_zoom = 3;
static padData g_pd[2];
static uint16_t g_ui_prev;

static void gpu_wait_finish(void)
{
    rsxSetWriteBackendLabel(g_ctx, GCM_LABEL_INDEX, g_label);
    rsxFlushBuffer(g_ctx);
    {
        int guard = 0;
        while (*(vu32 *)gcmGetLabelAddress(GCM_LABEL_INDEX) != g_label) {
            usleep(30);
            if ((++guard & 0x3FF) == 0) pump();
            if (guard > 100000) { logf_("AVISO: gpu_wait_finish agotó el tiempo (3 s)"); break; }
        }
    }
    ++g_label;
}

static void gpu_wait_idle(void)
{
    rsxSetWriteBackendLabel(g_ctx, GCM_LABEL_INDEX, g_label);
    rsxSetWaitLabel(g_ctx, GCM_LABEL_INDEX, g_label);
    ++g_label;
    gpu_wait_finish();
}

static void gpu_set_target(u32 idx)
{
    gcmSurface sf;
    memset(&sf, 0, sizeof sf);
    sf.colorFormat      = GCM_SURFACE_X8R8G8B8;
    sf.colorTarget      = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_RSX;
    sf.colorOffset[0]   = g_off[idx];
    sf.colorPitch[0]    = g_pitch;
    sf.colorLocation[1] = GCM_LOCATION_RSX;
    sf.colorLocation[2] = GCM_LOCATION_RSX;
    sf.colorLocation[3] = GCM_LOCATION_RSX;
    sf.colorOffset[1]   = 0;
    sf.colorOffset[2]   = 0;
    sf.colorOffset[3]   = 0;
    sf.colorPitch[1]    = 64;
    sf.colorPitch[2]    = 64;
    sf.colorPitch[3]    = 64;
    sf.depthFormat      = GCM_SURFACE_ZETA_Z16;
    sf.depthLocation    = GCM_LOCATION_RSX;
    sf.depthOffset      = g_doff;
    sf.depthPitch       = g_dpitch;
    sf.type             = GCM_SURFACE_TYPE_LINEAR;
    sf.antiAlias        = GCM_SURFACE_CENTER_1;
    sf.width            = g_dw;
    sf.height           = g_dh;
    sf.x                = 0;
    sf.y                = 0;
    rsxSetSurface(g_ctx, &sf);
}

static void gpu_init(void)
{
    videoState state;
    videoConfiguration vconfig;
    videoResolution res;
    void *host_addr = memalign(1024 * 1024, HOST_SIZE);
    int i;

    rsxInit(&g_ctx, CB_SIZE, HOST_SIZE, host_addr);

    videoGetState(0, 0, &state);
    logf_("video: modo de la TV resolucion id=%d", (int)state.displayMode.resolution);
    {
        int rid = (int)state.displayMode.resolution;
        if (g_cfg.res == 720 && rid != VIDEO_RESOLUTION_720) {
            if (videoGetResolutionAvailability(VIDEO_PRIMARY, VIDEO_RESOLUTION_720, VIDEO_ASPECT_AUTO, 0) == 1) {
                rid = VIDEO_RESOLUTION_720;
                logf_("video: forzando 720p (res=720)");
            } else logf_("AVISO: la TV no ofrece 720p, sigo con la resolucion actual");
        }
        videoGetResolution(rid, &res);
        state.displayMode.resolution = (u8)rid;
    }

    memset(&vconfig, 0, sizeof vconfig);
    vconfig.resolution = state.displayMode.resolution;
    vconfig.format     = VIDEO_BUFFER_FORMAT_XRGB;
    vconfig.pitch      = res.width * sizeof(u32);

    gpu_wait_idle();
    videoConfigure(0, &vconfig, NULL, 0);
    videoGetState(0, 0, &state);
    logf_("video: configurado %ux%u", (unsigned)res.width, (unsigned)res.height);

    gcmSetFlipMode(GCM_FLIP_VSYNC);

    g_dw = res.width;
    g_dh = res.height;
    g_pitch = g_dw * sizeof(u32);
    g_cbuf[0] = (u32 *)rsxMemalign(64, g_dh * g_pitch);
    g_cbuf[1] = (u32 *)rsxMemalign(64, g_dh * g_pitch);
    rsxAddressToOffset(g_cbuf[0], &g_off[0]);
    rsxAddressToOffset(g_cbuf[1], &g_off[1]);
    gcmSetDisplayBuffer(0, g_off[0], g_pitch, g_dw, g_dh);
    gcmSetDisplayBuffer(1, g_off[1], g_pitch, g_dw, g_dh);

    g_dpitch = g_dw * sizeof(u32);
    g_dbuf = (u32 *)rsxMemalign(64, (g_dh * g_dpitch) * 2);
    rsxAddressToOffset(g_dbuf, &g_doff);

    for (i = 0; i < 2; i++) {
        g_tex[i] = (u32 *)rsxMemalign(64, SCR_W * SCR_H * 4);
        rsxAddressToOffset(g_tex[i], &g_texoff[i]);
        memset(g_tex[i], 0, SCR_W * SCR_H * 4);
        g_texval[i] = 0;
        *(vu32 *)gcmGetLabelAddress(LABEL_TEX0 + i) = 0;
    }

    g_zoom = (int)(g_dh / SCR_H);
    if (g_cfg.render && g_zoom > 3) g_zoom = 3;      /* escribir a mano en la VRAM es lento: x3 maximo (v1.3; antes x2) */
    if (g_cfg.zoom > 0 && g_cfg.zoom < g_zoom) g_zoom = g_cfg.zoom;
    if (g_zoom < 1) g_zoom = 1;
    if (g_zoom > 4) g_zoom = 4;
    memset(g_cbuf[0], 0, g_dh * g_pitch);
    memset(g_cbuf[1], 0, g_dh * g_pitch);
    logf_("video: zoom x%d  render=%s", g_zoom, g_cfg.render ? "cpu" : "gpu");

    gpu_set_target(g_cur);
}

static void gpu_flip(void)
{
    if (!g_first) {
        int guard = 0;
        unsigned long long pf_a = now_us();
        while (gcmGetFlipStatus() != 0) {
            usleep(200);
            if ((++guard & 0xFF) == 0) pump();
            if (guard > 15000) { logf_("AVISO: el flip no termino en 3 s"); break; }
        }
        pf_wait_cur += now_us() - pf_a;
        gcmResetFlipStatus();
    } else {
        gcmResetFlipStatus();
    }
    gcmSetFlip(g_ctx, g_cur);
    rsxFlushBuffer(g_ctx);
    gcmSetWaitFlip(g_ctx);
    g_cur ^= 1;
    gpu_set_target(g_cur);
    g_first = 0;
}

static void gpu_blit_canvas(void)
{
    gcmTransferScale scale;
    gcmTransferSurface surface;
    int sel = g_texsel;
    float zoom = (float)g_zoom;

    if (g_cfg.render) {
        /* Modo CPU: sin transferencia ni clear ni blend de la GPU; escribo directo en el buffer de pantalla */
        static unsigned cpu_frame[2];     /* un contador por buffer de pantalla (v1.4) */
        if (!g_first) {
            int guard = 0;
            unsigned long long pf_a = now_us();
            while (gcmGetFlipStatus() != 0 && guard++ < 15000) usleep(200);
            pf_wait_cur += now_us() - pf_a;
        }
        g_stage = "cpu-copia";
        /* v1.3: cada 4 cuadros DE CADA BUFFER se limpia lo que queda fuera del juego (bordes) para que no se quede el
         * residuo del XMB (reloj / bateria del mando); el juego mismo se repinta siempre.
         * v1.8.2: el escalado (modo de pantalla elegido en OPCIONES) y esa limpieza viven en canvas_blit_cpu. */
        if (g_hr_on) {                      /* v0.3.0: pantalla de menu a 1280x720 */
            hr_blit_display((uint32_t *)g_cbuf[g_cur], (int)g_dw, (int)g_dh);
            g_hr_on = 0;
            cpu_frame[0] = cpu_frame[1] = 0;   /* el primer cuadro de juego despues limpia los bordes */
            return;
        }
        canvas_blit_cpu((uint32_t *)g_cbuf[g_cur], (int)g_dw, (int)g_dh, g_ingame ? g_screen : MENU_SCREEN, g_zoom, (const uint32_t *)g_fb, &cpu_frame[g_cur & 1]);
        return;
    }

    g_texsel ^= 1;

    /* Esperar a que la GPU termine de leer ESTA textura (la uso cada 2 cuadros) antes de
     * escribirla otra vez; con tope de ~0,5 s para no quedarse esperando para siempre. */
    g_stage = "gpu-espera-textura";
    {
        int guard = 0;
        while (*(vu32 *)gcmGetLabelAddress(LABEL_TEX0 + sel) != g_texval[sel] && guard++ < 16000)
            usleep(30);
        if (guard >= 16000) logf_("AVISO: la GPU no libero la textura %d a tiempo", sel);
    }
    g_stage = "gpu-copia-textura";
    memcpy(g_tex[sel], g_fb, SCR_W * SCR_H * 4);

    rsxSetClearColor(g_ctx, 0x00000000);
    rsxSetClearDepthStencil(g_ctx, 0xffff);
    rsxClearSurface(g_ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A |
                           GCM_CLEAR_S | GCM_CLEAR_Z);

    rsxSetBlendFunc(g_ctx, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA,
                    GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA);
    rsxSetBlendEquation(g_ctx, GCM_FUNC_ADD, GCM_FUNC_ADD);
    rsxSetBlendEnable(g_ctx, GCM_TRUE);

    memset(&scale, 0, sizeof scale);
    scale.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE;
    scale.format     = GCM_TRANSFER_SCALE_FORMAT_A8R8G8B8;
    scale.origin     = GCM_TRANSFER_ORIGIN_CORNER;
    scale.operation  = GCM_TRANSFER_OPERATION_SRCCOPY_AND;
    scale.interp     = GCM_TRANSFER_INTERPOLATOR_NEAREST;
    scale.clipX = 0;
    scale.clipY = 0;
    scale.clipW = g_dw;
    scale.clipH = g_dh;
    scale.outX  = (g_dw - SCR_W * g_zoom) / 2;
    scale.outY  = (g_dh - SCR_H * g_zoom) / 2;
    scale.outW  = SCR_W * g_zoom;
    scale.outH  = SCR_H * g_zoom;
    scale.ratioX = rsxGetFixedSint32(1.f / zoom);
    scale.ratioY = rsxGetFixedSint32(1.f / zoom);
    scale.inX = rsxGetFixedUint16(0);
    scale.inY = rsxGetFixedUint16(0);
    scale.inW = SCR_W;
    scale.inH = SCR_H;
    scale.offset = g_texoff[sel];
    scale.pitch  = sizeof(u32) * SCR_W;

    surface.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8;
    surface.pitch  = g_pitch;
    surface.offset = g_off[g_cur];

    g_stage = "gpu-encolar-blit";
    rsxSetTransferScaleMode(g_ctx, GCM_TRANSFER_LOCAL_TO_LOCAL, GCM_TRANSFER_SURFACE);
    rsxSetTransferScaleSurface(g_ctx, &scale, &surface);

    /* la GPU escribe esta marca cuando termine el blit de esta textura */
    g_texval[sel]++;
    rsxSetWriteBackendLabel(g_ctx, LABEL_TEX0 + sel, g_texval[sel]);
}

static void present(void)
{
    unsigned long long pf_a = now_us();
    gpu_blit_canvas();
    g_stage = "gpu-flip";
    gpu_flip();
    g_stage = "ok";
    heartbeat();
    pf_draw_cur += now_us() - pf_a;       /* incluye la espera del vsync; pf_frame_end la descuenta */
}

static void sysutil_cb(u64 status, u64 param, void *usrdata)
{
    (void)param; (void)usrdata;
    if (status == SYSUTIL_EXIT_GAME) g_running = 0;
}

static void pump(void) { sysUtilCheckCallback(); au_pump(); }

static void exit_cb(void)
{
    sysUtilUnregisterCallback(SYSUTIL_EVENT_SLOT0);
    au_close();
    if (g_ctx) { gcmSetWaitFlip(g_ctx); rsxFinish(g_ctx, 1); }
}

static void platform_init(void)
{
    gpu_init();
    atexit(exit_cb);
    sysUtilRegisterCallback(0, sysutil_cb, NULL);
}

static void net_ensure(void)
{
    static int ready;
    if (!ready) { logf_("iniciando red"); netInitialize(); ready = 1; logf_("red lista"); }
}

/* Lee el mando 'port'; conserva el ultimo estado si no hay cambios */
static padData *pad_read(int port)
{
    padInfo pi;
    padData d;
    ioPadGetInfo(&pi);
    /* v1.9: un mando apagado/desconectado (o sin lectura todavia) debe quedar con las palancas en el CENTRO (128).
     * Con 0 la palanca parecia empujada a la izquierda/arriba y el jugador 2 se movia solo (error de la v1.8.1 en adelante). */
    if (!pi.status[port]) { memset(&g_pd[port], 0, sizeof g_pd[port]); g_pd[port].ANA_L_H = g_pd[port].ANA_L_V = g_pd[port].ANA_R_H = g_pd[port].ANA_R_V = 128; return &g_pd[port]; }
    memset(&d, 0, sizeof d);
    ioPadGetData(port, &d);
    if (d.len > 0) g_pd[port] = d;
    else if (!g_pd[port].ANA_L_H && !g_pd[port].ANA_L_V) g_pd[port].ANA_L_H = g_pd[port].ANA_L_V = g_pd[port].ANA_R_H = g_pd[port].ANA_R_V = 128;   /* aun sin lectura valida */
    return &g_pd[port];
}

/* v1.8.2: botones de la PS3 apretados, como mascara PB_BIT (los que se pueden asignar en OPCIONES) */
static uint32_t pad_buttons(const padData *d)
{
    uint32_t m = 0;
    if (d->BTN_CROSS)    m |= PB_BIT(PB_CROSS);
    if (d->BTN_CIRCLE)   m |= PB_BIT(PB_CIRCLE);
    if (d->BTN_SQUARE)   m |= PB_BIT(PB_SQUARE);
    if (d->BTN_TRIANGLE) m |= PB_BIT(PB_TRIANGLE);
    if (d->BTN_L1)       m |= PB_BIT(PB_L1);
    if (d->BTN_R1)       m |= PB_BIT(PB_R1);
    if (d->BTN_L2)       m |= PB_BIT(PB_L2);
    if (d->BTN_R2)       m |= PB_BIT(PB_R2);
    if (d->BTN_L3)       m |= PB_BIT(PB_L3);
    if (d->BTN_R3)       m |= PB_BIT(PB_R3);
    if (d->BTN_START)    m |= PB_BIT(PB_START);
    if (d->BTN_SELECT)   m |= PB_BIT(PB_SELECT);
    return m;
}

static uint16_t pad_nes_bits(int port)
{
    padData *d = pad_read(port);
    uint16_t dirs = 0;
    if (d->BTN_UP)     dirs |= NB_UP;
    if (d->BTN_DOWN)   dirs |= NB_DOWN;
    if (d->BTN_LEFT)   dirs |= NB_LEFT;
    if (d->BTN_RIGHT)  dirs |= NB_RIGHT;
    dirs |= stick_nes_bits(d->ANA_L_H, d->ANA_L_V);       /* palanca izquierda = cruz */
    return snes_bits(pad_buttons(d), dirs, port);
}

static uint16_t ui_edges(void)
{
    padData *d = pad_read(0);
    uint16_t c = 0, e;
    if (d->BTN_UP)     c |= UI_UP;
    if (d->BTN_DOWN)   c |= UI_DOWN;
    if (d->BTN_LEFT)   c |= UI_LEFT;
    if (d->BTN_RIGHT)  c |= UI_RIGHT;
    {   /* v1.8.1: palanca izquierda tambien mueve los menus */
        uint16_t sb = stick_nes_bits(d->ANA_L_H, d->ANA_L_V);
        if (sb & NB_UP)    c |= UI_UP;
        if (sb & NB_DOWN)  c |= UI_DOWN;
        if (sb & NB_LEFT)  c |= UI_LEFT;
        if (sb & NB_RIGHT) c |= UI_RIGHT;
    }
    if (d->BTN_CROSS)  c |= UI_OK;
    if (d->BTN_CIRCLE) c |= UI_CANCEL;
    if (d->BTN_START)  c |= UI_START;
    if (d->BTN_SQUARE) c |= UI_SQUARE;
    if (d->BTN_TRIANGLE) c |= UI_TRI;
    if (d->BTN_R1) c |= UI_R1;
    e = c & ~g_ui_prev;
    g_ui_prev = c;
    return e;
}

/* v0.2.9: R3 (clic de la palanca izquierda) abre el menu en partida (antes R2: un dedo que se escapaba abria el menu y frenaba la
 * partida online). prime=1 solo memoriza el estado actual, para ignorar un R3 que siga apretado al empezar la partida. */
static int exit_pressed(int prime, uint32_t frame)
{
    static int prev;
    padData *d = pad_read(0);
    int now = d->BTN_R3 ? 1 : 0;
    int e = now && !prev;
    (void)frame;
    prev = now;
    return prime ? 0 : e;
}

/* v0.3.5: L2 del mando 1 = captura de pantalla (solo en partida). prime=1 solo memoriza el estado actual. */
static int shot_pressed(int prime, uint32_t frame)
{
    static int prev;
    padData *d = pad_read(0);
    int now = d->BTN_L2 ? 1 : 0;
    int e = now && !prev;
    (void)frame;
    prev = now;
    return prime ? 0 : e;
}

/* medidas reales de la pantalla (la captura sale del mismo tamano que la imagen del juego) */
static void shot_geometry(int *dw, int *dh, int *z) { *dw = (int)g_dw; *dh = (int)g_dh; *z = g_zoom; }

/* descarta pulsaciones viejas del menu (memoriza lo que esta apretado ahora) */
static void ui_prime(void) { (void)ui_edges(); }

#else /* ------------------------- version de pruebas (PC) ------------- */

static int hr_platform_ok(void) { return getenv("NESNET_NOHR") == NULL; }   /* v0.3.0 (pruebas): NESNET_NOHR=1 usa el dibujo viejo */
static void pump(void) {}
static void present(void);                 /* definida mas abajo (puede volcar capturas de pantalla) */
static void net_ensure(void) {}

/* Pulsaciones simuladas del menu: u d l r = direcciones, x = OK, o = cancelar, s = START.
 * Al agotarse el guion (si habia uno) la app se cierra, para que las pruebas terminen solas. */
static const char *g_ui_script = "";
static int g_ui_has_script;
static uint32_t g_exit_at = 0xFFFFFFFEu;   /* prueba: frame en el que "se aprieta R2" (NESNET_R2) */
static uint32_t g_exit_at2 = 0xFFFFFFFEu;  /* prueba v1.9.1: segundo R2 (NESNET_R2B) */
static uint16_t ui_edges(void)
{
    char c = *g_ui_script;
    if (!c) { if (g_ui_has_script) g_running = 0; return 0; }
    g_ui_script++;
    switch (c) {
    case 'u': return UI_UP;
    case 'd': return UI_DOWN;
    case 'l': return UI_LEFT;
    case 'r': return UI_RIGHT;
    case 'x': return UI_OK;
    case 'o': return UI_CANCEL;
    case 's': return UI_START;
    case 'q': return UI_SQUARE;
    case 't': return UI_TRI;
    case 'm': return UI_R1;
    default:  return 0;
    }
}
static uint16_t pad_nes_bits(int port) { (void)port; return 0; }
static void ui_prime(void) {}
static int exit_pressed(int prime, uint32_t frame) { return !prime && (frame == g_exit_at || frame == g_exit_at2); }
/* prueba v0.3.5: "se aprieta L2" en los cuadros de NESNET_SHOTF=a,b,c (hasta 8) */
static uint32_t g_shot_at[8] = { NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME };
static int shot_pressed(int prime, uint32_t frame)
{
    int k;
    if (prime) return 0;
    for (k = 0; k < 8; k++) if (frame == g_shot_at[k]) return 1;
    return 0;
}
static void shot_geometry(int *dw, int *dh, int *z)
{
    const char *e = getenv("NESNET_SHOTGEOM");             /* prueba: "ancho,alto,zoom" */
    *dw = 1280; *dh = 720; *z = 3;
    if (e && strchr(e, ',')) { *dw = atoi(e); *dh = atoi(strchr(e, ',') + 1); if (strchr(strchr(e, ',') + 1, ',')) *z = atoi(strrchr(e, ',') + 1); }
}

/* Capturas de prueba: NESNET_SHOTDIR=carpeta NESNET_SHOTS=3,40,90 (numeros de present()) */
static void dump_ppm(const char *path);
static uint32_t g_present_n;
static unsigned long long g_fake_draw_us;      /* prueba v0.2.5: NESNET_FAKEDRAW_MS = costo simulado del dibujo */
static void present(void)
{
    const char *dir = getenv("NESNET_SHOTDIR"), *lst = getenv("NESNET_SHOTS");
    if (g_fake_draw_us) { unsigned long long t0 = now_us(); while (now_us() - t0 < g_fake_draw_us) {} pf_draw_cur += now_us() - t0; }
    heartbeat();
    g_present_n++;
    if (dir && lst) {
        const char *p = lst;
        while (*p) {
            if ((uint32_t)atoi(p) == g_present_n) {
                char path[400];
                snprintf(path, sizeof path, "%s/shot_%u.ppm", dir, (unsigned)g_present_n);
                dump_ppm(path);
            }
            while (*p && *p != ',') p++;
            if (*p == ',') p++;
        }
    }
    g_hr_on = 0;
}

/* Mando simulado: determinista por (jugador, frame); cambia cada 6 frames */
static uint16_t script_input(int slot, uint32_t f)
{
    uint32_t x = (f / 6 + 1) * 2654435761u ^ ((uint32_t)(slot + 1) * 40503u * 2246822519u);
    uint16_t b;
    x ^= x >> 15; x *= 2246822519u; x ^= x >> 13; x *= 3266489917u; x ^= x >> 16;
    b = (uint16_t)(x & 0xFFF);            /* 12 botones SNES */
    if ((b & NB_UP) && (b & NB_DOWN))   b &= ~NB_DOWN;
    if ((b & NB_LEFT) && (b & NB_RIGHT)) b &= ~NB_RIGHT;
    return b;
}
#endif

/* ------------------------------------------------------------------ */
/* Nucleo libretro (FCEUmm)                                            */
/* ------------------------------------------------------------------ */
static bool env_cb(unsigned cmd, void *data)
{
    switch (cmd) {
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
        enum retro_pixel_format f = *(enum retro_pixel_format *)data;
        if (f == RETRO_PIXEL_FORMAT_RGB565 || f == RETRO_PIXEL_FORMAT_XRGB8888) {
            g_pixfmt = (unsigned)f;
            return true;
        }
        return false;
    }
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
        *(const char **)data = g_dir;
        return true;
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        *(bool *)data = true;
        return true;
    case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
        return true;          /* Genesis Plus GX pide la entrada como RETRO_DEVICE_ID_JOYPAD_MASK */
    default:
        return false;
    }
}

static void video_cb(const void *data, unsigned w, unsigned h, size_t pitch)
{
    unsigned x, y, ox, oy, sx = 1, sy = 1, ow, oh;
    uint32_t hsh = 2166136261u;
    unsigned long long pf_a, pf_b;
    if (!data) return;                      /* frame repetido: no hay cambios */
    g_vid_fresh = 1;
    pf_a = now_us();
    if (w >= 400) sx = 2;                   /* alta resolucion (512 columnas): se toma 1 de cada 2 */
    if (h >= 400) sy = 2;                   /* entrelazado (448 lineas): se toma 1 de cada 2 */
    ow = w / sx; oh = h / sy;
    if (ow > SCR_W) ow = SCR_W;
    if (oh > SCR_H) oh = SCR_H;
    ox = (SCR_W - ow) / 2;
    oy = (SCR_H - oh) / 2;
    for (y = 0; y < SCR_W * SCR_H; y++) g_fb[y] = 0xFF000000;
    g_vx = (int)ox; g_vy = (int)oy; g_vw = (int)ow; g_vh = (int)oh;
    for (y = 0; y < oh; y++) {
        const uint8_t *row = (const uint8_t *)data + (size_t)(y * sy) * pitch;
        uint32_t *dst = &g_fb[(oy + y) * SCR_W + ox];
        for (x = 0; x < ow; x++) {
            uint32_t px;
            if (g_pixfmt == RETRO_PIXEL_FORMAT_RGB565) {
                uint32_t p = ((const uint16_t *)row)[x * sx];
                uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
                px = 0xFF000000u | (((r << 3) | (r >> 2)) << 16) |
                     (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
            } else {
                px = 0xFF000000u | (((const uint32_t *)row)[x * sx] & 0x00FFFFFFu);
            }
            dst[x] = px;
        }
    }
    pf_b = now_us();
    if (g_hash_on && g_hash_now) {
        /* v0.3.3: huella rapida: la imagen completa, un pixel entero por paso (antes 4 pasos por pixel) y en 4 carriles
         * independientes para que el procesador no espere cada multiplicacion. Cuesta unas 4-8 veces menos que la de antes. */
        uint32_t h0 = hsh, h1 = 0x9E3779B9u, h2 = 0x85EBCA6Bu, h3 = 0xC2B2AE35u;
        const uint32_t *fp = g_fb;
        for (y = 0; y < SCR_W * SCR_H; y += 4) {
            h0 = (h0 ^ fp[y])     * 16777619u;
            h1 = (h1 ^ fp[y + 1]) * 16777619u;
            h2 = (h2 ^ fp[y + 2]) * 16777619u;
            h3 = (h3 ^ fp[y + 3]) * 16777619u;
        }
        g_frame_crc = fnv_u32(fnv_u32(fnv_u32(h0, h1), h2), h3);
    }
    pf_vcb_cur  += pf_b - pf_a;
    pf_hash_cur += now_us() - pf_b;
}

static void audio_cb(int16_t l, int16_t r) { int16_t s2[2]; s2[0] = l; s2[1] = r; au_push(s2, 1); }
static size_t audio_batch_cb(const int16_t *d, size_t frames) { au_push(d, frames); return frames; }
static void input_poll_cb(void) {}
static int16_t input_state_cb(unsigned port, unsigned dev, unsigned idx, unsigned id)
{
    (void)idx;
    if (port > 4u || dev != RETRO_DEVICE_JOYPAD) return 0;
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)(g_pad[port] & 0x0FFF);
    if (id > 11) return 0;
    return (int16_t)((g_pad[port] >> id) & 1);
}

static int read_whole_file(const char *path, uint8_t **buf, size_t *size)
{
    FILE *f = fopen(path, "rb");
    long n;
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return 0; }
    *buf = (uint8_t *)malloc((size_t)n);
    if (!*buf || fread(*buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(*buf); *buf = NULL; return 0; }
    fclose(f);
    *size = (size_t)n;
    return 1;
}

static int hr_inflate_raw(const uint8_t *src, size_t n, uint8_t *out, size_t cap, size_t *outn);   /* definido mas abajo (lector de PNG) */

/* ---- v0.3.2: ROMs dentro de un .zip (igual que Katari v0.2.1). Se usa la primera entrada .sfc / .smc / .swc / .fig
 * (sin cifrar, guardada o deflate). El CRC con el que se emparejan las dos consolas es el de la ROM de dentro, asi que un
 * .zip y la misma ROM suelta se reconocen como el mismo juego (y comparten saves y estados). ---- */
#define ZIP_MAX_FILE  (9u * 1024u * 1024u)
#define ZIP_MAX_ROM   (8u * 1024u * 1024u + 512u)
static uint32_t zp_u16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t zp_u32(const uint8_t *p) { return zp_u16(p) | (zp_u16(p + 2) << 16); }
static int zp_rom_ext(const char *n, size_t len)
{
    char e[4];
    int i;
    if (len < 4 || n[len - 3] != '.') {
        if (len < 5 || n[len - 4] != '.') return 0;
        for (i = 0; i < 3; i++) e[i] = (char)tolower((unsigned char)n[len - 3 + i]);
        e[3] = 0;
        return !strcmp(e, "bin") || !strcmp(e, "gen") || !strcmp(e, "smd") || !strcmp(e, "sms");
    }
    e[0] = (char)tolower((unsigned char)n[len - 2]); e[1] = (char)tolower((unsigned char)n[len - 1]); e[2] = 0;
    return !strcmp(e, "md") || !strcmp(e, "gg") || !strcmp(e, "sg");
}
/* busca la entrada de la ROM; devuelve 1 y deja la posicion de sus datos, tamanos, metodo y CRC32 */
static int zip_find(const uint8_t *z, size_t n, size_t *dpos, size_t *csize, size_t *usize, int *method, uint32_t *crc, char *inner, size_t icap)
{
    size_t i, lo, cdo, p;
    uint32_t cnt, k;
    if (n < 22) return 0;
    lo = n > 65557 ? n - 65557 : 0;
    for (i = n - 22 + 1; i-- > lo; ) if (zp_u32(z + i) == 0x06054b50u) break;
    if (i + 1 == lo || zp_u32(z + i) != 0x06054b50u) return 0;
    cnt = zp_u16(z + i + 10); cdo = zp_u32(z + i + 16);
    p = cdo;
    for (k = 0; k < cnt; k++) {
        uint32_t flags, meth, comp, unc, nl, el, cl, lho, c32;
        size_t ldn, lde;
        if (p + 46 > n || zp_u32(z + p) != 0x02014b50u) return 0;
        flags = zp_u16(z + p + 8); meth = zp_u16(z + p + 10); c32 = zp_u32(z + p + 16);
        comp = zp_u32(z + p + 20); unc = zp_u32(z + p + 24);
        nl = zp_u16(z + p + 28); el = zp_u16(z + p + 30); cl = zp_u16(z + p + 32); lho = zp_u32(z + p + 42);
        if (p + 46 + nl > n) return 0;
        if (!(flags & 1) && (meth == 0 || meth == 8) && unc >= 32u * 1024u && unc <= ZIP_MAX_ROM &&
            zp_rom_ext((const char *)z + p + 46, nl) && (!inner || nl < icap)) {
            if ((size_t)lho + 30 > n || zp_u32(z + lho) != 0x04034b50u) return 0;
            ldn = zp_u16(z + lho + 26); lde = zp_u16(z + lho + 28);
            *dpos = (size_t)lho + 30 + ldn + lde;
            if (*dpos > n || comp > n - *dpos) return 0;
            *csize = comp; *usize = unc; *method = (int)meth; *crc = c32;
            if (inner) {
                const char *nm = (const char *)z + p + 46;
                size_t b = nl;
                while (b > 0 && nm[b - 1] != '/' && nm[b - 1] != '\\') b--;
                memcpy(inner, nm + b, nl - b); inner[nl - b] = 0;
            }
            return 1;
        }
        p += 46 + nl + el + cl;
    }
    return 0;
}
static int path_is_zip(const char *path)
{
    size_t n = strlen(path);
    return n > 4 && path[n - 4] == '.' && tolower((unsigned char)path[n - 3]) == 'z' && tolower((unsigned char)path[n - 2]) == 'i' && tolower((unsigned char)path[n - 1]) == 'p';
}
/* lee una ROM: archivo normal o la ROM de dentro de un .zip. inner (opcional) recibe el nombre del archivo de dentro. */
static int read_rom_file(const char *path, uint8_t **buf, size_t *size, char *inner, size_t icap)
{
    uint8_t *z = NULL, *out;
    size_t zn = 0, dpos, cs, us, got = 0;
    int meth, ok = 0;
    uint32_t c32;
    char nm[300];
    if (inner && icap) inner[0] = 0;
    if (!path_is_zip(path)) return read_whole_file(path, buf, size);
    if (!read_whole_file(path, &z, &zn)) return 0;
    if (zn > ZIP_MAX_FILE || !zip_find(z, zn, &dpos, &cs, &us, &meth, &c32, nm, sizeof nm)) { free(z); logf_("zip: %s no trae una ROM de Sega valida", path); return 0; }
    out = (uint8_t *)malloc(us);
    if (out) {
        if (meth == 0) { if (cs == us) { memcpy(out, z + dpos, us); ok = 1; } }
        else ok = hr_inflate_raw(z + dpos, cs, out, us, &got) && got == us;
        if (ok && crc32_buf(out, us) != c32) { ok = 0; logf_("zip: CRC de %s no coincide (zip danado)", nm); }
    }
    free(z);
    if (!ok) { free(out); logf_("zip: no pude descomprimir %s", path); return 0; }
    *buf = out; *size = us;
    if (inner && icap) snprintf(inner, icap, "%s", nm);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Selector de ROMs (v1.7): USRDIR/roms/, reconocidas por su cabecera  */
/* ------------------------------------------------------------------ */
typedef struct { char name[ROM_NAMELEN]; uint32_t size; uint32_t crc; int has_crc; } RomEnt;   /* v1.9: tamano y CRC32 (el CRC se calcula al detenerse el cursor) */
static RomEnt g_roms[ROM_MAX];
static int    g_nroms;

static int name_cmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'a' && x <= 'z') x -= 32;
        if (y >= 'a' && y <= 'z') y -= 32;
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}

static int rom_cmp(const void *a, const void *b)
{
    return name_cmp(((const RomEnt *)a)->name, ((const RomEnt *)b)->name);
}

/* 1 si el archivo parece una ROM de SNES: archivo normal, tamano razonable y extension .md/.bin/.gen/.smd/.sms/.gg/.sg */
static int is_snes_file(const char *path)
{
    struct stat st;
    const char *dot = strrchr(path, '.');
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    if (path_is_zip(path)) return st.st_size >= 100 && (unsigned long long)st.st_size <= ZIP_MAX_FILE;   /* v0.3.2: .zip con una ROM dentro */
    if (st.st_size < 8 * 1024 || st.st_size > 8 * 1024 * 1024 + 512) return 0;
    if (!dot) return 0;
    return !name_cmp(dot, ".MD") || !name_cmp(dot, ".BIN") || !name_cmp(dot, ".GEN") || !name_cmp(dot, ".SMD") ||
           !name_cmp(dot, ".SMS") || !name_cmp(dot, ".GG") || !name_cmp(dot, ".SG");
}

static void roms_scan(void)
{
    char dir[300], path[420];
    DIR *d;
    struct dirent *e;
    g_nroms = 0;
    snprintf(dir, sizeof dir, "%s/roms", g_dir);
    mkdir(dir, 0777);                    /* si no existe, la crea para que se sepa donde van las ROMs */
    { char cdir[420]; snprintf(cdir, sizeof cdir, "%s/covers", g_dir); mkdir(cdir, 0777); }   /* v0.3.1: tambien la de caratulas */
    d = opendir(dir);
    if (!d) { logf_("roms: no pude abrir %s (errno=%d)", dir, errno); return; }
    while ((e = readdir(d)) != NULL && g_nroms < ROM_MAX) {
        if (e->d_name[0] == '.') continue;
        if (strlen(e->d_name) >= ROM_NAMELEN) { logf_("roms: nombre demasiado largo, lo salto"); continue; }
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (!is_snes_file(path)) continue;
        snprintf(g_roms[g_nroms].name, ROM_NAMELEN, "%s", e->d_name);
        {
            struct stat st;
            g_roms[g_nroms].size = stat(path, &st) == 0 ? (uint32_t)st.st_size : 0;
            g_roms[g_nroms].crc = 0;
            g_roms[g_nroms].has_crc = 0;
            if (path_is_zip(path)) {              /* v0.3.2: el tamano que se muestra es el de la ROM de dentro */
                uint8_t *zb = NULL;
                size_t zn = 0, dp, cs, us;
                int me, okz = 0;
                uint32_t c32;
                if (read_whole_file(path, &zb, &zn)) {
                    if (zip_find(zb, zn, &dp, &cs, &us, &me, &c32, NULL, 0)) { g_roms[g_nroms].size = (uint32_t)us; okz = 1; }
                    free(zb);
                }
                if (!okz) { logf_("roms: %s no trae una ROM de Sega dentro: no se lista", e->d_name); continue; }
            }
        }
        g_nroms++;
    }
    closedir(d);
    if (g_nroms > 1) qsort(g_roms, (size_t)g_nroms, sizeof g_roms[0], rom_cmp);
    logf_("roms: %d ROM(s) en %s", g_nroms, dir);
}

/* Algunas ROMs traen 512 bytes de cabecera de copiador al inicio (tamano = multiplo de 1024 + 512). Para comparar la ROM
 * entre las dos consolas se calcula el CRC32 SIN esa cabecera: asi un .smc con cabecera y el mismo juego en .sfc sin ella
 * se reconocen como la misma ROM. */
static uint32_t snes_crc(const uint8_t *d, size_t n)
{
    return crc32_buf(d, n);          /* Sega: el CRC de toda la ROM (el nucleo ya sabe leer .smd) */
}

/* 1 si la cabecera dice que el cartucho trae el chip Super FX (GSU). Se miran las dos posiciones habituales de la cabecera
 * (LoROM $7FC0, HiROM $FFC0) y solo se acepta si el checksum de la cabecera es coherente (complemento + suma = $FFFF). */
static int snes_is_superfx(const uint8_t *d, size_t n)
{
    size_t off = 0, bases[2] = { 0x7FC0u, 0xFFC0u }, k;
    (void)d; (void)n; (void)off; (void)bases; (void)k;
    return 0;
    for (k = 0; k < 2; k++) {
        size_t b = off + bases[k];
        unsigned chip, comp, sum;
        if (n < b + 0x20) continue;
        comp = d[b + 0x1C] | ((unsigned)d[b + 0x1D] << 8);
        sum  = d[b + 0x1E] | ((unsigned)d[b + 0x1F] << 8);
        if ((comp ^ sum) != 0xFFFFu) continue;
        chip = d[b + 0x16];
        if ((chip >> 4) == 1 && (chip & 0x0Fu) >= 3) return 1;
    }
    return 0;
}

/* Adaptador de 4 mandos por defecto, segun el campo de mandos de la cabecera del Mega Drive (offset 0x190):
 * 'O' = J-Cart (sin adaptador), '4' = Team Player; si no, 4-Way Play (los juegos de EA). El host lo puede cambiar con triangulo. */
static int sega_adapter_default(const uint8_t *d, size_t n)
{
    size_t i;
    int jc = 0, tp = 0;
    if (n >= 0x1A0 && !memcmp(d + 0x100, "SEGA", 4)) {
        for (i = 0x190; i < 0x1A0; i++) { if (d[i] == 'O') jc = 1; if (d[i] == '4') tp = 1; }
    }
    return jc ? ADP_AUTO : tp ? ADP_TEAM : ADP_WAY;
}

/* Lee la ROM g_roms[idx] y la deja como la activa (g_rom/g_romcrc). 1 = bien */
static int rom_load(int idx)
{
    char path[420];
    uint8_t *buf = NULL;
    size_t sz = 0;
    char inner[300];
    g_rom_why = "";
    snprintf(path, sizeof path, "%s/roms/%s", g_dir, g_roms[idx].name);
    if (!read_rom_file(path, &buf, &sz, inner, sizeof inner)) { logf_("roms: no pude leer %s", path); if (path_is_zip(path)) g_rom_why = "NO PUDE ABRIR EL .ZIP"; return 0; }
    if (snes_is_superfx(buf, sz))           /* v0.3.4: el Super FX ya se acepta (el nucleo Snes9x 2010 lo emula); solo se anota */
        logf_("roms: %s trae el chip Super FX (activado desde la v0.3.4)", g_roms[idx].name);
    free(g_rom);
    g_rom = buf;
    g_romsz = sz;
    g_romcrc = snes_crc(g_rom, g_romsz);
    g_adapter = sega_adapter_default(g_rom, g_romsz);
    if (inner[0]) { snprintf(g_cfg.rom, sizeof g_cfg.rom, "%s/roms/%s", g_dir, inner); logf_("roms: ROM dentro del zip: %s", inner); }
    else snprintf(g_cfg.rom, sizeof g_cfg.rom, "%s", path);
    snprintf(g_rom_name, sizeof g_rom_name, "%s", g_roms[idx].name);
    logf_("ROM elegida: %s  %u bytes  crc32=%08X", g_rom_name, (unsigned)g_romsz, (unsigned)g_romcrc);
    return 1;
}

static void core_boot(void)
{
    retro_set_environment(env_cb);
    retro_set_video_refresh(video_cb);
    retro_set_audio_sample(audio_cb);
    retro_set_audio_sample_batch(audio_batch_cb);
    retro_set_input_poll(input_poll_cb);
    retro_set_input_state(input_state_cb);
    retro_init();
}


static void core_log_av(void)
{
    struct retro_system_av_info av;
    memset(&av, 0, sizeof av);
    retro_get_system_av_info(&av);
    if (av.timing.sample_rate >= 8000.0 && av.timing.sample_rate <= 96000.0) g_au_inrate = av.timing.sample_rate;
    logf_("audio: el nucleo entrega %d Hz a %d cuadros/s", (int)g_au_inrate, (int)(av.timing.fps + 0.5));
}

/* SOLO: dos mandos normales (puertos 1 y 2) */
/* Genesis Plus GX lee la ROM siempre desde un ARCHIVO (no usa los bytes que se le pasan). Si la ROM es un archivo normal se
 * usa tal cual; si viene de un .zip se escribe una copia temporal USRDIR/rom_tmp.<ext> con la extension de la ROM de dentro. */
static char g_core_path[460];
static const char *core_rom_path(void)
{
    FILE *f = fopen(g_cfg.rom, "rb");
    const char *dot = strrchr(g_cfg.rom, '.'), *sl = strrchr(g_cfg.rom, '/');
    if (f) { fclose(f); return g_cfg.rom; }
    snprintf(g_core_path, sizeof g_core_path, "%s/rom_tmp%s", g_dir, (dot && (!sl || dot > sl) && strlen(dot) < 6) ? dot : ".md");
    f = fopen(g_core_path, "wb");
    if (!f) { logf_("AVISO: no pude escribir %s", g_core_path); return g_cfg.rom; }
    fwrite(g_rom, 1, g_romsz, f);
    fclose(f);
    logf_("rom del zip copiada a %s", g_core_path);
    return g_core_path;
}

static int core_load(void)
{
    struct retro_game_info gi;
    if (g_core_loaded) return 1;
    memset(&gi, 0, sizeof gi);
    gi.path = core_rom_path();
    gi.data = g_rom;
    gi.size = g_romsz;
    if (!retro_load_game(&gi)) { g_err = "EL NUCLEO NO PUDO CARGAR LA ROM"; return 0; }
    retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
    retro_set_controller_port_device(1, RETRO_DEVICE_JOYPAD);
    core_log_av();
    g_core_loaded = 1;
    return 1;
}

/* 2 VS 2: 4 mandos con el adaptador que elige el host (4-Way Play, Team Player o J-Cart).
 * Snes9x 2010 solo reparte las 4 entradas en los juegos de su lista interna (Super Bomberman 3 esta); en los demas el
 * multitap copia al jugador 2. Necesita GET_INPUT_BITMASKS (ver env_cb). */
static int core_load4(void)
{
    struct retro_game_info gi;
    if (g_core_loaded) return 1;
    memset(&gi, 0, sizeof gi);
    gi.path = core_rom_path();
    gi.data = g_rom;
    gi.size = g_romsz;
    if (!retro_load_game(&gi)) { g_err = "EL NUCLEO NO PUDO CARGAR LA ROM"; return 0; }
    if (g_adapter == ADP_WAY) {
        retro_set_controller_port_device(0, SEGA_DEV_6B_WAYPLAY);          /* 4-Way Play: jugadores 1 a 4 */
    } else if (g_adapter == ADP_TEAM) {
        retro_set_controller_port_device(0, SEGA_DEV_6B_TEAM);             /* Team Player en el puerto 1: jugadores 1 a 4 */
        retro_set_controller_port_device(1, RETRO_DEVICE_NONE);
    } else {
        retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);          /* sin adaptador: 2 puertos (+2 mas si es J-Cart) */
        retro_set_controller_port_device(1, RETRO_DEVICE_JOYPAD);
    }
    logf_("4 jugadores: adaptador %s", adapter_names[g_adapter]);
    core_log_av();
    g_core_loaded = 1;
    return 1;
}

static void core_unload(void)
{
    if (g_core_loaded) { retro_unload_game(); g_core_loaded = 0; }
}

/* ------------------------------------------------------------------ */
/* v1.9: guardado de bateria (SRAM) - SOLO en el modo SOLO              */
/* Archivo: USRDIR/saves/<CRC32 de la ROM>.srm (asi renombrar la ROM no pierde el guardado).                      */
/* En online NO se carga ni se guarda nada: las dos consolas tienen que empezar con la misma memoria, si no se       */
/* desincronizan, y ademas una partida online no debe pisar tu guardado.                                          */
/* ------------------------------------------------------------------ */
#define SRAM_MAX 0x20000
static uint8_t g_sram_last[SRAM_MAX];     /* lo ultimo escrito en disco (para guardar solo si cambio) */
static size_t  g_sram_lastsz;
static int     g_sram_on;                 /* 1 = esta partida guarda (solo SOLO, y solo si el juego tiene bateria) */

static void sram_path(char *out, size_t cap)
{
    snprintf(out, cap, "%s/saves/%08X.srm", g_dir, (unsigned)g_romcrc);
}

static uint8_t *sram_ptr(size_t *sz)
{
    void *p = retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
    size_t n = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
    if (!p || n == 0 || n > SRAM_MAX) return NULL;
    *sz = n;
    return (uint8_t *)p;
}

/* Llamar justo despues de core_load() en el modo SOLO: carga el guardado si existe */
static void sram_begin(void)
{
    size_t n = 0, fsz = 0;
    uint8_t *p, *buf = NULL;
    char path[420], tmp[440];
    int got;
    g_sram_on = 0; g_sram_lastsz = 0;
    p = sram_ptr(&n);
    if (!p) { logf_("guardado: este juego no usa memoria de bateria"); return; }
    g_sram_on = 1;
    sram_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    got = read_whole_file(path, &buf, &fsz);
    if (!got) got = read_whole_file(tmp, &buf, &fsz);          /* si se corto la luz justo al guardar, queda el .tmp completo */
    if (got) {
        if (fsz == n) { memcpy(p, buf, n); logf_("guardado: cargado %s (%u bytes)", path, (unsigned)n); }
        else {
            char old[450];
            snprintf(old, sizeof old, "%s.old", path);
            remove(old);
            rename(path, old);                                   /* no lo borro: queda como .old */
            logf_("AVISO: el guardado tenia %u bytes y el juego pide %u: lo movi a .old y empiezo de cero", (unsigned)fsz, (unsigned)n);
        }
        free(buf);
    } else {
        logf_("guardado: partida nueva (aun no hay %s)", path);
    }
    memcpy(g_sram_last, p, n);
    g_sram_lastsz = n;
}

/* Escribe el guardado si cambio desde la ultima vez (force = siempre). */
static void sram_save(int force)
{
    size_t n = 0;
    uint8_t *p;
    char dir[320], path[420], tmp[440];
    FILE *f;
    int ok;
    if (!g_sram_on) return;
    p = sram_ptr(&n);
    if (!p || n != g_sram_lastsz) return;
    if (!force && !memcmp(p, g_sram_last, n)) return;
    snprintf(dir, sizeof dir, "%s/saves", g_dir);
    mkdir(dir, 0777);
    sram_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f) { logf_("AVISO: no pude crear %s (errno=%d)", tmp, errno); return; }
    ok = fwrite(p, 1, n, f) == n;
    if (fclose(f) != 0) ok = 0;
    if (!ok) { logf_("AVISO: no pude escribir el guardado"); remove(tmp); return; }
    remove(path);
    if (rename(tmp, path) != 0) { logf_("AVISO: no pude renombrar el guardado (queda %s)", tmp); return; }
    memcpy(g_sram_last, p, n);
    logf_("guardado: escrito %s (%u bytes)", path, (unsigned)n);
}

/* ------------------------------------------------------------------ */
/* v1.9.1: estados guardados (savestates) - SOLO en el modo SOLO         */
/* Archivo: USRDIR/saves/<CRC32 de la ROM>_<ranura 1..3>.sta. En online NO existen (las dos consolas tendrian que     */
/* cargar el mismo estado a la vez y se desincronizarian).                                                         */
/* ------------------------------------------------------------------ */
#define STATE_SLOTS 6                     /* v0.2.8: 6 ranuras (antes 3); las 1 a 3 de antes siguen siendo las mismas */
#define STATE_MAX   0x200000
static int  g_state_slot;                 /* ranura elegida en el menu (0..STATE_SLOTS-1); se recuerda mientras la app esta abierta */
static char g_toast[48];                  /* aviso corto sobre la imagen (guardado, cargado, error) */
static int  g_toast_n;

static void toast(const char *s) { snprintf(g_toast, sizeof g_toast, "%s", s); g_toast_n = 150; }

/* ------------------------------------------------------------------ */
/* v0.3.5: capturas de pantalla (L2 del mando 1, en partida)            */
/* USRDIR/screenshots/<ROM>_NNNN.png, del mismo tamano que la imagen del juego en la TV (pantalla elegida en OPCIONES).   */
/* PNG comprimido: filtro Sub o Arriba por fila (lo que de menos) + deflate con codigos fijos y busqueda de repeticiones  */
/* (ventana de 32 KB). Las filas repetidas por el zoom y los pixeles repetidos por el ancho quedan casi en nada.          */
/* Solo es local: no toca la red ni el juego (en online cada consola captura lo suyo).                                    */
/* ------------------------------------------------------------------ */
static uint32_t g_png_tab[256];
static int      g_png_tab_ok;

static uint32_t png_crc_upd(uint32_t c, const uint8_t *d, size_t n)
{
    if (!g_png_tab_ok) {
        uint32_t i;
        int k;
        for (i = 0; i < 256; i++) {
            uint32_t v = i;
            for (k = 0; k < 8; k++) v = (v & 1u) ? (0xEDB88320u ^ (v >> 1)) : (v >> 1);
            g_png_tab[i] = v;
        }
        g_png_tab_ok = 1;
    }
    while (n--) c = g_png_tab[(c ^ *d++) & 0xFFu] ^ (c >> 8);
    return c;
}

static void png_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* salida del deflate: se junta en un buffer y se escribe en trozos IDAT de hasta 64 KB */
#define ZW_CHUNK 65536
typedef struct {
    FILE    *f;
    uint8_t  buf[ZW_CHUNK + 16];
    size_t   n;
    uint32_t bb;
    int      bc, ok;
} ZWriter;

static void zw_flush(ZWriter *z)
{
    uint8_t h[8], t[4];
    uint32_t crc;
    if (!z->n || !z->ok) { z->n = 0; return; }
    png_be32(h, (uint32_t)z->n); memcpy(h + 4, "IDAT", 4);
    crc = png_crc_upd(0xFFFFFFFFu, h + 4, 4);
    crc = png_crc_upd(crc, z->buf, z->n);
    png_be32(t, ~crc);
    if (fwrite(h, 1, 8, z->f) != 8 || fwrite(z->buf, 1, z->n, z->f) != z->n || fwrite(t, 1, 4, z->f) != 4) z->ok = 0;
    z->n = 0;
}

static void zw_byte(ZWriter *z, uint8_t b) { z->buf[z->n++] = b; if (z->n >= ZW_CHUNK) zw_flush(z); }

static void zw_bits(ZWriter *z, uint32_t v, int n)           /* n <= 24; bits en orden LSB primero (deflate) */
{
    z->bb |= v << z->bc;
    z->bc += n;
    while (z->bc >= 8) { zw_byte(z, (uint8_t)z->bb); z->bb >>= 8; z->bc -= 8; }
}

static uint32_t zw_rev(uint32_t c, int n) { uint32_t r = 0; while (n--) { r = (r << 1) | (c & 1u); c >>= 1; } return r; }

static void zw_sym(ZWriter *z, int s)                         /* codigo fijo de literal/largo (RFC 1951 3.2.6) */
{
    if (s < 144)      zw_bits(z, zw_rev(0x30u + (uint32_t)s, 8), 8);
    else if (s < 256) zw_bits(z, zw_rev(0x190u + (uint32_t)(s - 144), 9), 9);
    else if (s < 280) zw_bits(z, zw_rev((uint32_t)(s - 256), 7), 7);
    else              zw_bits(z, zw_rev(0xC0u + (uint32_t)(s - 280), 8), 8);
}

static const uint16_t zl_base[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t  zl_ext[29]  = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t zd_base[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const uint8_t  zd_ext[30]  = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };

static void zw_match(ZWriter *z, int len, int dist)
{
    int i = 28, j = 29;
    while (zl_base[i] > len) i--;
    zw_sym(z, 257 + i);
    if (zl_ext[i]) zw_bits(z, (uint32_t)(len - zl_base[i]), zl_ext[i]);
    while (zd_base[j] > dist) j--;
    zw_bits(z, zw_rev((uint32_t)j, 5), 5);
    if (zd_ext[j]) zw_bits(z, (uint32_t)(dist - zd_base[j]), zd_ext[j]);
}

#define ZH_BITS 15
#define ZH_SIZE (1 << ZH_BITS)
#define ZWIN    32768
static int32_t g_zh_head[ZH_SIZE];
static int32_t g_zh_prev[ZWIN];

/* comprime d[0..n) como un solo bloque deflate de codigos fijos (sin la cabecera zlib) */
static void zw_deflate(ZWriter *z, const uint8_t *d, size_t n)
{
    size_t i = 0;
    int k;
    for (k = 0; k < ZH_SIZE; k++) g_zh_head[k] = -1;
    zw_bits(z, 1, 1);                                          /* ultimo bloque */
    zw_bits(z, 1, 2);                                          /* tipo 1 = codigos fijos */
#define ZH(p) ((((uint32_t)(p)[0] << 10) ^ ((uint32_t)(p)[1] << 5) ^ (uint32_t)(p)[2]) & (ZH_SIZE - 1))
    while (i < n) {
        int best = 0, bd = 0;
        if (i + 3 <= n) {
            uint32_t h = ZH(d + i);
            int32_t cand = g_zh_head[h];
            int chain = 24;
            size_t maxl = n - i < 258 ? n - i : 258;
            while (cand >= 0 && i - (size_t)cand <= ZWIN && chain-- > 0) {
                const uint8_t *a = d + cand, *b = d + i;
                if (a[best] == b[best] && a[0] == b[0] && a[1] == b[1]) {
                    size_t l = 2;
                    while (l < maxl && a[l] == b[l]) l++;
                    if ((int)l > best) { best = (int)l; bd = (int)(i - (size_t)cand); if (l == maxl) break; }
                }
                {
                    int32_t nx = g_zh_prev[cand & (ZWIN - 1)];
                    if (nx >= cand) break;                     /* casilla ya reutilizada (fuera de la ventana) */
                    cand = nx;
                }
            }
            g_zh_prev[i & (ZWIN - 1)] = g_zh_head[h];
            g_zh_head[h] = (int32_t)i;
        }
        if (best >= 3) {
            size_t e = i + (size_t)best, p;
            zw_match(z, best, bd);
            for (p = i + 1; p < e; p++) {
                if (p + 3 <= n) { uint32_t h = ZH(d + p); g_zh_prev[p & (ZWIN - 1)] = g_zh_head[h]; g_zh_head[h] = (int32_t)p; }
            }
            i = e;
        } else {
            zw_sym(z, d[i]);
            i++;
        }
    }
#undef ZH
    zw_sym(z, 256);                                            /* fin del bloque */
    if (z->bc > 0) { zw_byte(z, (uint8_t)z->bb); z->bb = 0; z->bc = 0; }
}

static int g_shotj_vx, g_shotj_vy, g_shotj_vw = SCR_W, g_shotj_vh = SCR_H, g_shotj_dh = 720;   /* region de la imagen y alto de pantalla de la captura */
/* Escribe el lienzo 'fb' (320x240) como PNG RGB escalado igual que canvas_blit_cpu (modo mode, ancho de pantalla dw, vertical z).
 * 1 = bien (con el ancho y el alto en outw y outh), 0 = fallo (el archivo parcial se borra) */
static int shot_write_png(const char *path, const uint32_t *fb, int mode, int dw, int z, int *outw, int *outh)
{
    static const uint8_t sig[8]  = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    static const uint8_t iend[12] = { 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82 };
    static int cm[COLMAP_MAX];
    static uint8_t cur[3 * COLMAP_MAX], prv[3 * COLMAP_MAX];
    int ow, oh;
    int svx = g_shotj_vx, svy = g_shotj_vy, svw = g_shotj_vw, svh = g_shotj_vh, lasts = -1;
    int rowb, x, y, k, ok;
    uint8_t hd[33], tail[4];
    uint8_t *raw, *p;
    uint32_t ad_a = 1, ad_b = 0;
    size_t rn, j;
    ZWriter *zw;
    FILE *f;
    (void)z;
    vis_geom(mode, dw, g_shotj_dh, svw, svh, &ow, &oh);
    if (ow < 1) return 0;
    rowb = 3 * ow;
    rn = (size_t)oh * (size_t)(1 + rowb);
    raw = (uint8_t *)malloc(rn);
    zw = (ZWriter *)malloc(sizeof *zw);
    if (!raw || !zw) { free(raw); free(zw); return 0; }
    for (x = 0; x < ow; x++) cm[x] = svx + x * svw / ow;
    /* 1) filas filtradas: la primera copia de cada fila del juego elige Sub o Arriba (la suma menor); las copias del zoom = Arriba (todo 0) */
    p = raw;
    memset(prv, 0, (size_t)rowb);
    for (y = 0; y < oh; y++) {
        int sy = svy + y * svh / oh;
        const uint32_t *src = fb + sy * SCR_W;
        uint8_t *q = cur;
        unsigned long su = 0, sp = 0;
        if (y > 0 && sy == lasts) { *p++ = 2; memset(p, 0, (size_t)rowb); p += rowb; continue; }
        lasts = sy;
        for (x = 0; x < ow; x++) { uint32_t px = src[cm[x]]; *q++ = (uint8_t)(px >> 16); *q++ = (uint8_t)(px >> 8); *q++ = (uint8_t)px; }
        for (x = 0; x < rowb; x++) {
            int du = (int8_t)(uint8_t)(cur[x] - (y ? prv[x] : 0)), ds = (int8_t)(uint8_t)(cur[x] - (x >= 3 ? cur[x - 3] : 0));
            su += (unsigned long)(du < 0 ? -du : du);
            sp += (unsigned long)(ds < 0 ? -ds : ds);
        }
        if (y > 0 && su <= sp) {
            *p++ = 2;
            for (x = 0; x < rowb; x++) *p++ = (uint8_t)(cur[x] - prv[x]);
        } else {
            *p++ = 1;
            for (x = 0; x < rowb; x++) *p++ = (uint8_t)(cur[x] - (x >= 3 ? cur[x - 3] : 0));
        }
        memcpy(prv, cur, (size_t)rowb);
    }
    for (j = 0; j < rn; ) {                                    /* Adler-32 de los datos sin comprimir */
        size_t m = rn - j > 5552 ? 5552 : rn - j, e = j + m;
        for (; j < e; j++) { ad_a += raw[j]; ad_b += ad_a; }
        ad_a %= 65521u; ad_b %= 65521u;
    }
    f = fopen(path, "wb");
    if (!f) { free(raw); free(zw); return 0; }
    memcpy(hd, sig, 8);
    png_be32(hd + 8, 13); memcpy(hd + 12, "IHDR", 4);
    png_be32(hd + 16, (uint32_t)ow); png_be32(hd + 20, (uint32_t)oh);
    hd[24] = 8; hd[25] = 2; hd[26] = 0; hd[27] = 0; hd[28] = 0;                 /* 8 bits, RGB, sin interlace */
    png_be32(hd + 29, ~png_crc_upd(0xFFFFFFFFu, hd + 12, 17));
    ok = fwrite(hd, 1, 33, f) == 33;
    /* 2) zlib: cabecera + deflate + Adler-32, repartido en trozos IDAT */
    memset(zw, 0, sizeof *zw);
    zw->f = f; zw->ok = ok;
    zw_byte(zw, 0x78); zw_byte(zw, 0x01);
    zw_deflate(zw, raw, rn);
    png_be32(tail, (ad_b << 16) | ad_a);
    for (k = 0; k < 4; k++) zw_byte(zw, tail[k]);
    zw_flush(zw);
    ok = zw->ok;
    ok = ok && fwrite(iend, 1, 12, f) == 12;
    if (fclose(f) != 0) ok = 0;
    free(raw); free(zw);
    if (!ok) { remove(path); return 0; }
    if (outw) *outw = ow;
    if (outh) *outh = oh;
    return 1;
}

static int file_exists(const char *path) { FILE *f = fopen(path, "rb"); if (!f) return 0; fclose(f); return 1; }

static char g_shot_last[48];                  /* ROM de la ultima captura y su ultimo numero (para no revisar desde el 1 cada vez) */
static int  g_shot_n;

/* v0.3.6: la captura se guarda en un hilo aparte. El hilo principal solo copia la imagen (256x240, menos de 1 ms) y sigue;
 * el PNG (filtro + deflate) y la escritura al disco los hace el hilo. Asi el juego no se detiene y en online el otro no espera.
 * El hilo no toca nada del juego ni de la red, no escribe en el log ni en la pantalla: deja el resultado y el hilo principal
 * lo anota y avisa (shot_poll, una vez por cuadro). Solo hay una captura en curso a la vez. */
static uint32_t g_shotj_fb[SCR_W * SCR_H];    /* copia de la imagen para el hilo */
static char     g_shotj_base[48];             /* nombre de la ROM ya limpio */
static int      g_shotj_mode, g_shotj_dw, g_shotj_z;
static int      g_shotj_busy;                 /* 1 = hay un hilo trabajando (solo lo cambia el hilo principal) */
static volatile int g_shotj_done;             /* lo pone el hilo al terminar */
static int      g_shotj_n, g_shotj_w, g_shotj_h;   /* resultado: numero (0 = fallo), ancho y alto */
static uint32_t g_shotj_t0, g_shotj_ms;       /* inicio y duracion del guardado */
static unsigned long long g_shotj_pause_us;   /* lo que se detuvo el hilo principal (copia + crear el hilo) */
static char     g_shotj_msg[520];             /* aviso de error del hilo (vacio = bien) */
static int      g_shotj_bg;                   /* 1 = se guardo en el hilo, 0 = sin hilo */

/* trabajo del hilo: numero libre, PNG temporal, renombrar. Usa solo las copias de arriba. */
static void shot_job(void)
{
    char dir[320], path[420], tmp[440];
    int n, w = 0, h = 0;
    g_shotj_msg[0] = 0;
    g_shotj_n = 0;
    snprintf(dir, sizeof dir, "%s/screenshots", g_dir);
    mkdir(dir, 0777);
    if (strcmp(g_shotj_base, g_shot_last)) { snprintf(g_shot_last, sizeof g_shot_last, "%s", g_shotj_base); g_shot_n = 0; }
    for (n = g_shot_n + 1; n < 10000; n++) {
        snprintf(path, sizeof path, "%s/%s_%04d.png", dir, g_shotj_base, n);
        if (!file_exists(path)) break;
    }
    if (n >= 10000) { snprintf(g_shotj_msg, sizeof g_shotj_msg, "AVISO: captura: ya hay 9999 capturas de este juego"); goto fin; }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!shot_write_png(tmp, g_shotj_fb, g_shotj_mode, g_shotj_dw, g_shotj_z, &w, &h)) {
        snprintf(g_shotj_msg, sizeof g_shotj_msg, "AVISO: captura: no pude escribir %s (errno=%d)", tmp, errno); goto fin;
    }
    remove(path);
    if (rename(tmp, path) != 0) { snprintf(g_shotj_msg, sizeof g_shotj_msg, "AVISO: captura: no pude renombrar (queda %s)", tmp); goto fin; }
    g_shot_n = n;
    g_shotj_n = n; g_shotj_w = w; g_shotj_h = h;
    snprintf(g_shotj_msg, sizeof g_shotj_msg, "%s", path);
fin:
    g_shotj_ms = now_ms() - g_shotj_t0;
}

#ifdef NESNET_PS3
static sys_ppu_thread_t g_shotj_tid;
static void shot_thread(void *a)
{
    (void)a;
    shot_job();
    __sync_synchronize();                     /* el resultado queda escrito antes de avisar */
    g_shotj_done = 1;
    sysThreadExit(0);
}
/* prioridad 1500: menos que el hilo principal (1000), para no quitarle tiempo al juego; la PS3 tiene 2 hilos de hardware */
static int shot_thread_start(void) { return sysThreadCreate(&g_shotj_tid, shot_thread, NULL, 1500, 0x20000, THREAD_JOINABLE, (char *)"captura") == 0; }
static void shot_thread_join(void) { u64 r = 0; sysThreadJoin(g_shotj_tid, &r); }
#else
static pthread_t g_shotj_tid;
static void *shot_thread(void *a)
{
    (void)a;
    { const char *e = getenv("NESNET_SHOTSLOW"); if (e) usleep((useconds_t)atoi(e) * 1000u); }   /* prueba: hilo lento a proposito */
    shot_job();
    __sync_synchronize();
    g_shotj_done = 1;
    return NULL;
}
static int shot_thread_start(void) { if (getenv("NESNET_SHOTNOTHREAD")) return 0; return pthread_create(&g_shotj_tid, NULL, shot_thread, NULL) == 0; }
static void shot_thread_join(void) { pthread_join(g_shotj_tid, NULL); }
#endif

/* anota en el log y avisa en pantalla el resultado de la ultima captura */
static void shot_report(void)
{
    char tb[48];
    if (g_shotj_n > 0) {
        logf_("captura: guardada %s (%dx%d, pantalla=%s) en %u ms %s; el juego se detuvo %u us",
              g_shotj_msg, g_shotj_w, g_shotj_h, screen_names[g_shotj_mode], (unsigned)g_shotj_ms,
              g_shotj_bg ? "en segundo plano" : "sin hilo", (unsigned)g_shotj_pause_us);
        snprintf(tb, sizeof tb, "CAPTURA GUARDADA %04d", g_shotj_n);
    } else {
        logf_("%s", g_shotj_msg[0] ? g_shotj_msg : "AVISO: captura: fallo");
        snprintf(tb, sizeof tb, "NO SE PUDO GUARDAR LA CAPTURA");
    }
    toast(tb);
}

/* una vez por cuadro: si el hilo ya termino, lo recoge y avisa */
static void shot_poll(void)
{
    if (!g_shotj_busy || !g_shotj_done) return;
    __sync_synchronize();
    shot_thread_join();
    g_shotj_busy = 0;
    shot_report();
}

/* espera a que termine la captura en curso (al salir de la partida, para que el visor la vea entera) */
static void shot_wait(void)
{
    if (!g_shotj_busy) return;
    shot_thread_join();
    __sync_synchronize();
    g_shotj_busy = 0;
    shot_report();
}

/* Toma la captura de la imagen del juego (g_fb, todavia sin textos): copia y la guarda el hilo */
static void shot_do(void)
{
    int dw = 1280, dh = 720, z = 3, k = 0;
    size_t len, dot, j;
    unsigned long long u0 = now_us();
    if (g_shotj_busy) {                       /* todavia se guarda la anterior (L2 muy seguido): esta no se toma */
        logf_("captura: L2 ignorado, todavia se guarda la anterior");
        toast("ESPERA: GUARDANDO LA CAPTURA ANTERIOR");
        return;
    }
    shot_geometry(&dw, &dh, &z);
    g_shotj_mode = g_cfg.render ? g_screen : 0;   /* con el dibujo por GPU la pantalla siempre es ORIGINAL */
    g_shotj_dw = dw; g_shotj_z = z; g_shotj_dh = dh;
    g_shotj_vx = g_vx; g_shotj_vy = g_vy; g_shotj_vw = g_vw; g_shotj_vh = g_vh;
    /* nombre: la ROM sin extension; solo letras, numeros, - y _ (lo demas pasa a _) */
    len = strlen(g_rom_name);
    dot = len;
    for (j = len; j > 0; j--) if (g_rom_name[j - 1] == '.') { dot = j - 1; break; }
    if (dot == 0) dot = len;
    for (j = 0; j < dot && k < 40; j++) {
        char c = g_rom_name[j];
        g_shotj_base[k++] = (char)(((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_') ? c : '_');
    }
    g_shotj_base[k] = 0;
    if (!g_shotj_base[0]) snprintf(g_shotj_base, sizeof g_shotj_base, "captura");
    memcpy(g_shotj_fb, g_fb, sizeof g_shotj_fb);
    (void)png_crc_upd(0, NULL, 0);            /* la tabla del CRC se arma aqui, no en el hilo */
    g_shotj_t0 = now_ms();
    g_shotj_done = 0;
    __sync_synchronize();
    if (shot_thread_start()) {
        g_shotj_busy = 1;
        g_shotj_bg = 1;
        g_shotj_pause_us = now_us() - u0;
    } else {                                  /* sin hilo: se guarda aqui mismo, como en la v0.3.5 */
        logf_("AVISO: captura: no pude crear el hilo; se guarda sin hilo (el juego se detiene un momento)");
        g_shotj_bg = 0;
        shot_job();
        g_shotj_pause_us = now_us() - u0;
        shot_report();
    }
}

static void state_path(int slot, char *out, size_t cap)
{
    snprintf(out, cap, "%s/saves/%08X_%d.sta", g_dir, (unsigned)g_romcrc, slot + 1);
}

static int state_exists(int slot)
{
    char path[420];
    FILE *f;
    state_path(slot, path, sizeof path);
    f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static int state_save(int slot)
{
    size_t n = retro_serialize_size();
    uint8_t *buf;
    char dir[320], path[420], tmp[440];
    FILE *f;
    int ok;
    if (n == 0 || n > STATE_MAX) { logf_("AVISO: estado: el nucleo pide %u bytes (no valido)", (unsigned)n); return 0; }
    buf = (uint8_t *)malloc(n);
    if (!buf) { logf_("AVISO: estado: sin memoria para %u bytes", (unsigned)n); return 0; }
    if (!retro_serialize(buf, n)) { free(buf); logf_("AVISO: estado: el nucleo no pudo guardar"); return 0; }
    snprintf(dir, sizeof dir, "%s/saves", g_dir);
    mkdir(dir, 0777);
    state_path(slot, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f) { free(buf); logf_("AVISO: no pude crear %s (errno=%d)", tmp, errno); return 0; }
    ok = fwrite(buf, 1, n, f) == n;
    if (fclose(f) != 0) ok = 0;
    if (!ok) { free(buf); remove(tmp); logf_("AVISO: no pude escribir el estado"); return 0; }
    remove(path);
    if (rename(tmp, path) != 0) { free(buf); logf_("AVISO: no pude renombrar el estado (queda %s)", tmp); return 0; }
    logf_("estado: guardado ranura %d (%u bytes, crc %08X)", slot + 1, (unsigned)n, (unsigned)crc32_buf(buf, n));
    free(buf);
    return 1;
}

static int state_load(int slot)
{
    size_t n = retro_serialize_size(), fsz = 0;
    uint8_t *buf = NULL;
    char path[420];
    int ok;
    state_path(slot, path, sizeof path);
    if (!read_whole_file(path, &buf, &fsz)) { logf_("estado: la ranura %d esta vacia", slot + 1); return -1; }
    if (fsz != n) {
        free(buf);
        logf_("AVISO: estado: la ranura %d tiene %u bytes y el nucleo pide %u: no la cargo", slot + 1, (unsigned)fsz, (unsigned)n);
        return 0;
    }
    ok = retro_unserialize(buf, fsz) ? 1 : 0;
    logf_("estado: cargada ranura %d (%u bytes, crc %08X) %s", slot + 1, (unsigned)fsz, (unsigned)crc32_buf(buf, fsz), ok ? "OK" : "FALLO");
    free(buf);
    return ok;
}

/* v0.2.7: lee la ranura a memoria (para mandarsela al amigo en ONLINE). 1 = bien (el que llama libera *buf) */
static int state_read(int slot, uint8_t **buf, size_t *n)
{
    size_t want = retro_serialize_size(), fsz = 0;
    char path[420];
    uint8_t *b = NULL;
    state_path(slot, path, sizeof path);
    if (!read_whole_file(path, &b, &fsz)) { logf_("estado: la ranura %d esta vacia", slot + 1); return 0; }
    if (fsz != want || fsz == 0 || fsz > STATE_MAX) {
        free(b);
        logf_("AVISO: estado: la ranura %d tiene %u bytes y el nucleo pide %u: no la cargo", slot + 1, (unsigned)fsz, (unsigned)want);
        return 0;
    }
    *buf = b;
    *n = fsz;
    return 1;
}

static void step_frame(uint16_t p1, uint16_t p2)
{
    g_pad[0] = p1;
    g_pad[1] = p2;
    retro_run();
}

/* 4 mandos (puerto 1 + multitap del puerto 2) */
static void step_frame4(uint16_t p1, uint16_t p2, uint16_t p3, uint16_t p4)
{
    g_pad[0] = p1;
    g_pad[1] = p2;
    g_pad[2] = p3;
    g_pad[3] = p4;
    g_pad[4] = 0;
    {
        unsigned long long pf_a = now_us();
        retro_run();
        pf_run_cur += now_us() - pf_a;
    }
}

/* ------------------------------------------------------------------ */
/* Red: mensajes de 16 bytes, TCP, poll() con espera propia            */
/* ------------------------------------------------------------------ */
enum { M_HELLO = 1, M_PING, M_PONG, M_CFG, M_START, M_INPUT, M_QUIT, M_REJECT, M_RESET, M_STATE, M_GAME, M_PADS };   /* M_RESET (frame = cuadro en que ambos reinician); v0.3.9: M_GAME (cambio de juego), M_PADS ("2 EN MANDO 1": frame = cuadro F en que los dos lo aplican, v1 = 0/1) */
/* v0.2.7: M_STATE = el host manda un estado guardado: frame = cuadro en que los dos lo cargan, v1 = bytes, v2 = CRC32 de los datos;
 * justo despues de este mensaje de 20 bytes vienen v1 bytes sin marco (ver net_send_raw / net_recv_raw).
 * M_PING durante una partida es solo un "sigo aqui" (el otro lado lo ignora): se manda cada 2 s con el menu de R2 abierto. */

typedef struct {
    uint8_t  type, a;
    uint16_t input;
    uint32_t frame, v1, v2, v3;     /* v3: en M_INPUT, los 2 mandos de la consola (16 bits cada uno) */
} Msg;

static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t get32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

static int net_send(const Msg *m)
{
    uint8_t b[MSG_SIZE];
    int off = 0;
    memset(b, 0, sizeof b);
    b[0] = m->type; b[1] = m->a; b[2] = m->input >> 8; b[3] = m->input & 0xFF;
    put32(b + 4, m->frame); put32(b + 8, m->v1); put32(b + 12, m->v2); put32(b + 16, m->v3);
#ifdef NESNET_HOST
    { const char *j = getenv("NESNET_JITTER_MS"); if (j && atoi(j) > 0) sleep_ms(rand() % (atoi(j) + 1)); }
#endif
    while (off < MSG_SIZE) {
        int n = (int)send(g_net, (const char *)b + off, MSG_SIZE - off, 0);
        if (n <= 0) return 0;
        off += n;
    }
    return 1;
}

/* Espera a que 'fd' tenga evento; 1 = listo, 0 = agotado, -1 = error */
static int fd_wait(int fd, short ev, int timeout_ms)
{
    uint32_t t0 = now_ms();
    for (;;) {
        struct pollfd p;
        int r;
        p.fd = fd; p.events = ev; p.revents = 0;
        r = poll(&p, 1, 0);
        if (r < 0) return -1;
        if (r > 0) return 1;
        if ((int)(now_ms() - t0) >= timeout_ms) return 0;
        pump();
        if (!g_running) return -1;
        sleep_ms(2);
    }
}

/* 1 = mensaje, 0 = tiempo agotado, -1 = error / conexion cerrada */
static int net_recv(Msg *m, int timeout_ms)
{
    uint32_t t0 = now_ms();
    for (;;) {
        if (g_rxlen >= MSG_SIZE) {
            const uint8_t *b = g_rx;
            m->type = b[0]; m->a = b[1]; m->input = (uint16_t)((b[2] << 8) | b[3]);
            m->frame = get32(b + 4); m->v1 = get32(b + 8); m->v2 = get32(b + 12); m->v3 = get32(b + 16);
            memmove(g_rx, g_rx + MSG_SIZE, g_rxlen - MSG_SIZE);
            g_rxlen -= MSG_SIZE;
            return 1;
        }
        {
            int left = timeout_ms - (int)(now_ms() - t0);
            int r = fd_wait(g_net, POLLIN, left > 0 ? left : 0);
            int n;
            if (r < 0) return -1;
            if (r == 0) return 0;
            n = (int)recv(g_net, (char *)g_rx + g_rxlen, (int)sizeof g_rx - g_rxlen, 0);
            if (n <= 0) return -1;
            g_rxlen += n;
        }
    }
}

/* v0.2.7: bloques grandes sin marco (estados guardados), justo despues de un mensaje M_STATE. net_recv_raw primero vacia lo que
 * net_recv ya dejo leido en g_rx (el mensaje y los primeros bytes pueden llegar juntos). Cada espera se renueva con cada trozo
 * recibido o enviado: se rinde solo si pasan 20 s sin avanzar nada. */
static int net_send_raw(const uint8_t *src, size_t len)
{
    size_t off = 0;
    uint32_t t0 = now_ms();
    while (off < len) {
        int r = fd_wait(g_net, POLLOUT, 100), n;
        size_t chunk = len - off > 16384 ? 16384 : len - off;
        if (r < 0) return 0;
        if (r == 0) { if ((int)(now_ms() - t0) > 20000) return 0; continue; }
        n = (int)send(g_net, (const char *)src + off, chunk, 0);
        if (n <= 0) return 0;
        off += (size_t)n;
        t0 = now_ms();
    }
    return 1;
}

static int net_recv_raw(uint8_t *dst, size_t len)
{
    size_t got = 0;
    uint32_t t0 = now_ms();
    if (g_rxlen > 0) {
        size_t k = (size_t)g_rxlen < len ? (size_t)g_rxlen : len;
        memcpy(dst, g_rx, k);
        memmove(g_rx, g_rx + k, (size_t)g_rxlen - k);
        g_rxlen -= (int)k;
        got = k;
    }
    while (got < len) {
        int r = fd_wait(g_net, POLLIN, 200), n;
        size_t want = len - got > 65536 ? 65536 : len - got;
        if (r < 0) return 0;
        if (r == 0) { if ((int)(now_ms() - t0) > 20000) return 0; continue; }
        n = (int)recv(g_net, (char *)dst + got, (int)want, 0);
        if (n <= 0) return 0;
        got += (size_t)n;
        t0 = now_ms();
    }
    return 1;
}

static void sock_nonblock(int fd, int on)
{
#ifdef NESNET_PS3
    int v = on;
    setsockopt(fd, SOL_SOCKET, SO_NBIO, &v, sizeof v);
#else
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
}

static void sock_nodelay(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);   /* si falla, no pasa nada */
}

/* v1.6: diagnostico de connect. kind: 0 ok, 1 sin respuesta (timeout), 2 rechazado o error de red, 3 sin socket */
static int      g_conn_kind;
static int      g_conn_err;
static uint32_t g_conn_ms;

static int tcp_connect(uint32_t ip, int port, int timeout_ms)
{
    struct sockaddr_in a;
    uint32_t t0 = now_ms();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    g_conn_kind = 0; g_conn_err = 0; g_conn_ms = 0;
    if (fd < 0) { g_conn_kind = 3; g_conn_err = errno; goto fail; }
    sock_nonblock(fd, 1);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(ip);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        int err = 0, r;
        socklen_t l = sizeof err;
        r = fd_wait(fd, POLLOUT, timeout_ms);
        if (r <= 0) { g_conn_kind = (r == 0) ? 1 : 2; closesocket(fd); goto fail; }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) == 0 && err != 0) {
            g_conn_kind = 2; g_conn_err = err; closesocket(fd); goto fail;
        }
    }
    sock_nonblock(fd, 0);
    sock_nodelay(fd);
    g_conn_ms = now_ms() - t0;
    return fd;
fail:
    g_conn_ms = now_ms() - t0;
    logf_("connect %u.%u.%u.%u:%d FALLO: %s (error=%d) tras %u ms",
          (unsigned)(ip >> 24), (unsigned)((ip >> 16) & 255), (unsigned)((ip >> 8) & 255), (unsigned)(ip & 255), port,
          g_conn_kind == 1 ? "SIN RESPUESTA (timeout)" : g_conn_kind == 3 ? "NO SE PUDO CREAR EL SOCKET" : "RECHAZADO O ERROR DE RED",
          g_conn_err, (unsigned)g_conn_ms);
    return -1;
}

static int tcp_listen(int port)
{
    struct sockaddr_in a;
    int one = 1, rb, rl;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { logf_("escucha: socket() fallo (errno=%d)", errno); return -1; }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    rb = bind(fd, (struct sockaddr *)&a, sizeof a);
    rl = rb < 0 ? -1 : listen(fd, 1);
    logf_("escucha: puerto TCP %d  bind=%d listen=%d", port, rb, rl);
    if (rb < 0 || rl < 0) { closesocket(fd); return -1; }
    return fd;
}

static int parse_ip(const char *s, uint32_t *out)
{
    unsigned a, b, c, d;
    char tail;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) < 4) return 0;
    if (a > 255 || b > 255 || c > 255 || d > 255) return 0;
    *out = (a << 24) | (b << 16) | (c << 8) | d;
    return 1;
}

/* IP publica: GET http://api.ipify.org (devuelve solo la IP en texto) */
static int get_public_ip(uint32_t *ip)
{
    static const char req[] =
        "GET / HTTP/1.0\r\nHost: api.ipify.org\r\nConnection: close\r\n\r\n";
    struct hostent *he;
    uint8_t *b;
    char buf[512];
    int fd, n, len = 0;
    char *body;
    uint32_t sip;

    he = gethostbyname("api.ipify.org");
    if (!he || !he->h_addr_list || !he->h_addr_list[0]) return 0;
    b = (uint8_t *)he->h_addr_list[0];
    sip = ((uint32_t)b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
    fd = tcp_connect(sip, 80, 6000);
    if (fd < 0) return 0;
    if (send(fd, req, (int)sizeof req - 1, 0) <= 0) { closesocket(fd); return 0; }
    while (len < (int)sizeof buf - 1 && fd_wait(fd, POLLIN, 6000) > 0) {
        n = (int)recv(fd, buf + len, (int)sizeof buf - 1 - len, 0);
        if (n <= 0) break;
        len += n;
    }
    closesocket(fd);
    buf[len] = 0;
    body = strstr(buf, "\r\n\r\n");
    if (!body) return 0;
    body += 4;
    while (*body == ' ' || *body == '\r' || *body == '\n') body++;
    return parse_ip(body, ip);
}

/* ------------------------------------------------------------------ */
/* UPnP (v1.6): el host abre su puerto TCP en el router y lee la IP del */
/* router. Los pasos (SSDP -> descripcion del router -> llamadas SOAP)  */
/* siguen el netplay de Melee-PS3 (ps3/net/upnp.c, GPLv2 o posterior),  */
/* que ya conecto entre estas dos casas; aqui es una version propia     */
/* sobre los sockets de NesNet.                                         */
/* ------------------------------------------------------------------ */
typedef struct {
    int      router;      /* un router contesto por UPnP */
    int      opened;      /* el puerto lleva a esta consola */
    int      http;        /* estado HTTP del AddPortMapping (0 = no hubo) */
    int      error;       /* codigo de error UPnP (0 = ninguno) */
    uint32_t public_ip;   /* IP WAN que dice el router (0 = no la dio) */
    uint32_t local_ip;    /* IP de esta consola en la LAN (0 = no se pudo leer) */
} Upnp;

#define UPNP_BUF 12288
static char     g_ubuf[UPNP_BUF];
static uint32_t g_ctl_ip;
static int      g_ctl_port;
static char     g_ctl_path[160], g_ctl_svc[96];
static int      g_upnp_added, g_upnp_port;

#define IP4(ip) (unsigned)((ip) >> 24), (unsigned)(((ip) >> 16) & 255), (unsigned)(((ip) >> 8) & 255), (unsigned)((ip) & 255)

static int ip_privada(uint32_t ip)
{
    return (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 22) == ((100u << 2) | 1) ||
           (ip >> 24) == 127 || (ip >> 16) == 0xA9FE || ip == 0;
}

static void sa_fill(struct sockaddr_in *s, uint32_t ip, int port)
{
    memset(s, 0, sizeof *s);
#ifdef NESNET_PS3
    s->sin_len = sizeof *s;               /* PSL1GHT es BSD: con sin_len=0, sendto falla con ENOENT */
#endif
    s->sin_family = AF_INET;
    s->sin_port = htons((uint16_t)port);
    s->sin_addr.s_addr = htonl(ip);
}

/* IP de esta consola en su red local */
static uint32_t local_ip_get(void)
{
#ifdef NESNET_PS3
    static int loaded;
    union net_ctl_info info;
    if (!loaded) { loaded = 1; sysModuleLoad(SYSMODULE_NETCTL); netCtlInit(); }
    if (netCtlGetInfo(NET_CTL_INFO_IP_ADDRESS, &info) < 0) return 0;
    if (inet_addr(info.ip_address) == INADDR_NONE) return 0;
    return ntohl(inet_addr(info.ip_address));
#else
    const char *e = getenv("NESNET_LOCAL_IP");
    uint32_t ip;
    return (e && parse_ip(e, &ip)) ? ip : 0x7F000001u;
#endif
}

/* Un datagrama UDP y la primera respuesta (en resp). Devuelve los bytes o -1. Sigue atendiendo al sistema (pump). */
static int upnp_udp_ask(uint32_t ip, int port, const char *req, int len, char *resp, int cap, int ms)
{
    struct sockaddr_in s;
    struct timeval tv;
    uint32_t t0;
    int fd, n = -1;
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    tv.tv_sec = 0; tv.tv_usec = 100000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sa_fill(&s, ip, port);
    if (sendto(fd, req, (size_t)len, 0, (struct sockaddr *)&s, sizeof s) == len) {
        t0 = now_ms();
        for (;;) {
            socklen_t sl = sizeof s;
            int r = (int)recvfrom(fd, resp, (size_t)cap, 0, (struct sockaddr *)&s, &sl);
            if (r > 0) { n = r; break; }
            if ((int)(now_ms() - t0) >= ms) break;
            pump();
            if (!g_running) break;
            sleep_ms(2);
        }
    }
    closesocket(fd);
    return n;
}

/* Pide por HTTP/TCP y deja la respuesta (terminada en 0) en g_ubuf. Devuelve los bytes o -1. */
static int upnp_http(uint32_t ip, int port, const char *req, int ms)
{
    int fd, len = 0, n;
    fd = tcp_connect(ip, port, ms);
    if (fd < 0) return -1;
    if (send(fd, req, (int)strlen(req), 0) <= 0) { closesocket(fd); return -1; }
    while (len < UPNP_BUF - 1 && fd_wait(fd, POLLIN, ms) > 0) {
        n = (int)recv(fd, g_ubuf + len, UPNP_BUF - 1 - len, 0);
        if (n <= 0) break;
        len += n;
    }
    closesocket(fd);
    g_ubuf[len] = 0;
    return len > 0 ? len : -1;
}

/* Texto entre <name> y </name> a partir de p; devuelve donde acaba o NULL */
static const char *x_tag(const char *p, const char *name, char *out, size_t cap)
{
    char open[64], close_[64];
    const char *s, *e;
    size_t n;
    snprintf(open, sizeof open, "<%s>", name);
    snprintf(close_, sizeof close_, "</%s>", name);
    s = strstr(p, open);
    if (!s) return NULL;
    e = strstr(s, close_);
    if (!e) return NULL;
    s += strlen(open);
    n = (size_t)(e - s) < cap - 1 ? (size_t)(e - s) : cap - 1;
    memcpy(out, s, n);
    out[n] = 0;
    return e;
}

/* "http://a.b.c.d[:puerto]/ruta" */
static int x_url(const char *url, uint32_t *ip, int *port, char *path, size_t cap)
{
    unsigned a, b, c, d, pt = 80;
    const char *slash;
    if (strncmp(url, "http://", 7) != 0 || sscanf(url + 7, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
    if (a > 255 || b > 255 || c > 255 || d > 255) return 0;
    slash = strchr(url + 7, '/');
    sscanf(url + 7, "%*[0-9.]:%u", &pt);
    *ip = (a << 24) | (b << 16) | (c << 8) | d;
    *port = (int)pt;
    snprintf(path, cap, "%s", slash ? slash : "/");
    return 1;
}

static int ci_prefix(const char *s, const char *pre)
{
    for (; *pre; s++, pre++) {
        char x = *s, y = *pre;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}

/* Busca el router (SSDP), lee su descripcion y guarda la URL de control. 1 = encontrado */
static int upnp_discover(void)
{
    static const char search[] =
        "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\n"
        "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n";
    char url[192], path[160], req[360], type[96], ctl[160];
    uint32_t dip = 0;
    int dport = 0, n;
    const char *p;
    url[0] = 0;
#ifdef NESNET_HOST
    if (getenv("NESNET_UPNP_URL")) snprintf(url, sizeof url, "%s", getenv("NESNET_UPNP_URL"));
#endif
    if (!url[0]) {
        n = upnp_udp_ask(0xEFFFFFFAu, 1900, search, (int)sizeof search - 1, g_ubuf, UPNP_BUF - 1, 2000);
        if (n <= 0) { logf_("upnp: SSDP sin respuesta en 2 s (el router no tiene UPnP o lo bloquea)"); return 0; }
        g_ubuf[n] = 0;
        p = g_ubuf;
        while (p && !ci_prefix(p, "location:")) { p = strchr(p, '\n'); p = p ? p + 1 : NULL; }
        if (!p || sscanf(p + 9, " %191s", url) != 1) { logf_("upnp: la respuesta SSDP no trae LOCATION"); return 0; }
    }
    if (!x_url(url, &dip, &dport, path, sizeof path)) { logf_("upnp: URL de descripcion no valida: %s", url); return 0; }
    snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %u.%u.%u.%u:%d\r\nConnection: close\r\n\r\n", path, IP4(dip), dport);
    if (upnp_http(dip, dport, req, 3000) <= 0) { logf_("upnp: no pude leer la descripcion del router (%s)", url); return 0; }
    for (p = g_ubuf; (p = x_tag(p, "serviceType", type, sizeof type)) != NULL;) {
        if ((strstr(type, "WANIPConnection") || strstr(type, "WANPPPConnection")) && x_tag(p, "controlURL", ctl, sizeof ctl)) {
            snprintf(g_ctl_svc, sizeof g_ctl_svc, "%s", type);
            g_ctl_ip = dip; g_ctl_port = dport;
            if (ctl[0] == '/') { snprintf(g_ctl_path, sizeof g_ctl_path, "%s", ctl); return 1; }
            if (!strncmp(ctl, "http://", 7)) return x_url(ctl, &g_ctl_ip, &g_ctl_port, g_ctl_path, sizeof g_ctl_path);
            snprintf(g_ctl_path, sizeof g_ctl_path, "/%s", ctl);
            return 1;
        }
    }
    logf_("upnp: el router no ofrece WANIPConnection/WANPPPConnection");
    return 0;
}

/* Una llamada SOAP al router: estado HTTP (o -1); respuesta en g_ubuf; error UPnP en *err */
static int upnp_soap(const char *action, const char *args, int *err)
{
    static char body[1024], req[1792];
    char code[16], status[8];
    snprintf(body, sizeof body,
             "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s xmlns:u=\"%s\">%s</u:%s>"
             "</s:Body></s:Envelope>\r\n", action, g_ctl_svc, args, action);
    snprintf(req, sizeof req,
             "POST %s HTTP/1.0\r\nHost: %u.%u.%u.%u:%d\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n"
             "Content-Length: %d\r\nSOAPAction: \"%s#%s\"\r\nConnection: close\r\n\r\n%s",
             g_ctl_path, IP4(g_ctl_ip), g_ctl_port, (int)strlen(body), g_ctl_svc, action, body);
    *err = 0;
    if (upnp_http(g_ctl_ip, g_ctl_port, req, 3000) <= 0 || sscanf(g_ubuf, "HTTP/%*s %7s", status) != 1) return -1;
    if (x_tag(g_ubuf, "errorCode", code, sizeof code)) *err = atoi(code);
    return atoi(status);
}

/* Abre el puerto TCP en el router hacia esta consola y lee la IP del router */
static void upnp_open(int port, Upnp *u)
{
    char args[640], ip[20], value[40];
    unsigned a, b, c, d;
    int status, err = 0, lease = 7200;

    memset(u, 0, sizeof *u);
    u->local_ip = local_ip_get();
    logf_("upnp: IP local de la consola = %u.%u.%u.%u", IP4(u->local_ip));
    if (!upnp_discover()) return;
    u->router = 1;
    logf_("upnp: router en %u.%u.%u.%u:%d servicio=%s", IP4(g_ctl_ip), g_ctl_port, g_ctl_svc);
    if (upnp_soap("GetExternalIPAddress", "", &err) == 200 && x_tag(g_ubuf, "NewExternalIPAddress", value, sizeof value) &&
        sscanf(value, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a < 256 && b < 256 && c < 256 && d < 256) {
        u->public_ip = (a << 24) | (b << 16) | (c << 8) | d;
        logf_("upnp: IP WAN del router = %u.%u.%u.%u%s", IP4(u->public_ip), ip_privada(u->public_ip) ? "  (PRIVADA: CGNAT o doble NAT)" : "");
    } else {
        logf_("upnp: el router no dio su IP WAN (error=%d)", err);
    }
    if (!u->local_ip) { logf_("upnp: no conozco la IP local, no abro el puerto"); return; }
    snprintf(ip, sizeof ip, "%u.%u.%u.%u", IP4(u->local_ip));
    for (;;) {
        snprintf(args, sizeof args,
                 "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>TCP</NewProtocol>"
                 "<NewInternalPort>%d</NewInternalPort><NewInternalClient>%s</NewInternalClient><NewEnabled>1</NewEnabled>"
                 "<NewPortMappingDescription>MegaGenesis</NewPortMappingDescription><NewLeaseDuration>%d</NewLeaseDuration>",
                 port, port, ip, lease);
        status = upnp_soap("AddPortMapping", args, &err);
        if (err == 725 && lease != 0) { lease = 0; continue; }      /* el router solo acepta reglas permanentes */
        break;
    }
    u->http = status; u->error = err;
    if (status == 200) {
        u->opened = 1; g_upnp_added = 1; g_upnp_port = port;
    } else if (err == 718) {
        /* ya existia una regla: sirve si lleva a esta consola */
        snprintf(args, sizeof args,
                 "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>TCP</NewProtocol>", port);
        u->opened = upnp_soap("GetSpecificPortMappingEntry", args, &err) == 200 &&
                    x_tag(g_ubuf, "NewInternalClient", value, sizeof value) && !strcmp(value, ip);
    }
    logf_("upnp: AddPortMapping TCP %d -> %s: http=%d error=%d abierto=%d", port, ip, status, u->error, u->opened);
}

/* Quita la regla que puso upnp_open (si puso alguna) */
static void upnp_close(void)
{
    char args[256];
    int err = 0;
    if (!g_upnp_added) return;
    g_upnp_added = 0;
    snprintf(args, sizeof args,
             "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>TCP</NewProtocol>", g_upnp_port);
    upnp_soap("DeletePortMapping", args, &err);
    logf_("upnp: regla del puerto %d quitada del router (error=%d)", g_upnp_port, err);
}

/* v1.9.1: Codigo = IP publica del host como numero, en decimal de 10 digitos (con ceros a la izquierda).
 * El puerto ya NO viaja en el codigo: los dos usan el de config.txt (7777 por defecto). */
static void code_encode(uint32_t ip, int port, char *out)
{
    uint32_t v = ip;
    int i;
    (void)port;
    for (i = 9; i >= 0; i--) { out[i] = (char)('0' + (int)(v % 10)); v /= 10; }
    out[10] = 0;
}

static int code_decode(const char *code, uint32_t *ip, int *port)
{
    uint64_t v = 0;
    int i, n = 0;
    for (i = 0; code[i]; i++) {
        if (code[i] < '0' || code[i] > '9') continue;     /* ignora espacios y guiones */
        v = v * 10 + (uint64_t)(code[i] - '0');
        n++;
        if (n > 10) return 0;
    }
    if (n != 10 || v >= (1ULL << 32)) return 0;
    *ip = (uint32_t)v;
    *port = g_cfg.port;
    return *port > 0 && *ip != 0;
}

/* "1234567890" -> "123 456 7890" (solo para mostrarlo en pantalla) */
static void code_pretty(const char *code, char *out)
{
    int i, k = 0;
    for (i = 0; code[i] && i < 10; i++) {
        if (i == 3 || i == 6) out[k++] = ' ';
        out[k++] = code[i];
    }
    out[k] = 0;
}

/* ------------------------------------------------------------------ */
/* Handshake                                                           */
/* ------------------------------------------------------------------ */
static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static int clamp_i(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }



/* v1.8: COPIA de handshake_host / handshake_client para el modo de 4 (protocolo PROTO_VER4). Misma logica. */
static int handshake_host4(int *outD)
{
    Msg m;
    uint32_t rtt[5];
    int i, D, r;

    r = net_recv(&m, 10000);
    if (r <= 0 || m.type != M_HELLO) { g_err = "EL AMIGO NO RESPONDIO"; return 0; }
    if (m.frame != (uint32_t)g_proto) {
        memset(&m, 0, sizeof m); m.type = M_REJECT; m.v1 = 1; net_send(&m);
        g_err = "AMIGO EN OTRO MODO O VERSION DISTINTA"; return 0;
    }
    if (m.v1 != g_romcrc) {
        memset(&m, 0, sizeof m); m.type = M_REJECT; m.v1 = 2; net_send(&m);
        g_err = "ROM DISTINTA A LA DEL AMIGO"; return 0;
    }
    memset(&m, 0, sizeof m); m.type = M_HELLO; m.frame = (uint32_t)g_proto; m.v1 = g_romcrc;
    if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }

    for (i = 0; i < 5; i++) {
        uint32_t t0 = now_ms();
        memset(&m, 0, sizeof m); m.type = M_PING; m.v1 = (uint32_t)i;
        if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }
        r = net_recv(&m, 5000);
        if (r <= 0 || m.type != M_PONG || m.v1 != (uint32_t)i) { g_err = "FALLO LA MEDICION DE LATENCIA"; return 0; }
        rtt[i] = now_ms() - t0;
    }
    qsort(rtt, 5, sizeof rtt[0], cmp_u32);
    D = g_cfg.delay > 0 ? g_cfg.delay : clamp_i((int)((rtt[2] / 2 + 16) / 17) + 2, 3, 12);
    logf_("RTT mediana %u ms -> delay %d frames", (unsigned)rtt[2], D);

    memset(&m, 0, sizeof m); m.type = M_CFG; m.v1 = (uint32_t)D; m.v2 = rtt[2]; m.v3 = (uint32_t)g_adapter;
    if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }
    memset(&m, 0, sizeof m); m.type = M_START;
    if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }
    *outD = D;
    return 1;
}

static int handshake_client4(int *outD)
{
    Msg m;
    int r, D = 0, haveD = 0;
    uint32_t t0;

    memset(&m, 0, sizeof m); m.type = M_HELLO; m.frame = (uint32_t)g_proto; m.v1 = g_romcrc;
    if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }
    r = net_recv(&m, 10000);
    if (r <= 0) { g_err = "EL HOST NO RESPONDIO"; return 0; }
    if (m.type == M_REJECT) { g_err = (m.v1 == 2) ? "ROM DISTINTA A LA DEL HOST" : "ESA SALA NO ES DE MEGAGENESIS (O VERSION DISTINTA)"; return 0; }
    if (m.type != M_HELLO) { g_err = "RESPUESTA INVALIDA DEL HOST"; return 0; }

    t0 = now_ms();
    while (now_ms() - t0 < 20000) {
        r = net_recv(&m, 2000);
        if (r < 0) { g_err = "SE CORTO LA CONEXION"; return 0; }
        if (r == 0) continue;
        if (m.type == M_PING) {
            Msg p; memset(&p, 0, sizeof p); p.type = M_PONG; p.v1 = m.v1;
            if (!net_send(&p)) { g_err = "SE CORTO LA CONEXION"; return 0; }
        } else if (m.type == M_CFG) {
            D = (int)m.v1; haveD = 1;
            g_adapter = clamp_i((int)m.v3, 0, 2);
        } else if (m.type == M_START && haveD) {
            *outD = clamp_i(D, 1, 20);
            return 1;
        }
    }
    g_err = "TIEMPO AGOTADO EN EL INICIO";
    return 0;
}

/* ------------------------------------------------------------------ */
/* Bucle de partida                                                    */
/* ------------------------------------------------------------------ */
static uint32_t g_run_hash, g_frames_done;
static uint32_t g_maxframes;              /* 0 = sin limite (solo la version de pruebas lo usa) */
static int      g_desyncs;
static uint32_t g_first_desync;


/* v1.7: mini menu de salida (se abre con R2). Devuelve 1 si confirma salir (X), 0 si sigue jugando (O).
 * Dibuja encima de la imagen del juego y la restaura al cerrar. */
static uint32_t g_fb_save[SCR_W * SCR_H];

static int exit_menu(int online) __attribute__((unused));
static int exit_menu(int online)
{
    int r = -1, x, y;
    memcpy(g_fb_save, g_fb, sizeof g_fb);
    g_stage = "menu-salir";
    ui_prime();
    while (g_running && r < 0) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_OK) r = 1;
        else if (e & UI_CANCEL) r = 0;
        for (y = 76; y < 164; y++)
            for (x = 20; x < 236; x++)
                g_fb[y * SCR_W + x] = (y < 78 || y >= 162 || x < 22 || x >= 234) ? 0xFFFFFFFF : 0xFF101838;
        ui_center(90, "SALIR DE LA PARTIDA?", 1, 0xFFFFFFFF);
        ui_center(116, "X: SI      O: NO", 1, 0xFFFFD040);
        if (online) ui_center(138, "TERMINA LA PARTIDA PARA LOS DOS", 1, 0xFFFFC040);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    memcpy(g_fb, g_fb_save, sizeof g_fb);
    g_stage = "juego";
    return r == 1;
}

enum { MK_CONT, MK_SAVE, MK_LOAD, MK_RESET, MK_EXIT, MK_CHEATS, MK_GAME, MK_PADS };
static int g_pads_menu = -1;       /* v0.3.9: -1 = la fila "2 EN MANDO 1" no se ofrece; 0/1 = estado que se muestra (solo el host, 1 vs 1 online) */
static int  g_cht_applied;              /* v0.3.5: 1 = hay trucos puestos en el nucleo */
static void cheats_session_start(void);
static void cheats_menu(char *note, size_t cap);

/* ---- v0.3.0: menu en partida (R3) a 1280x720: el cuadro del juego queda atenuado al fondo ---- */
static void hr_alt_build(void)
{
    static int cm[960];
    int x, y;
    memcpy(g_hr_alt, g_hr_sky, sizeof g_hr_alt);
    for (x = 0; x < 960; x++) cm[x] = g_vx + x * g_vw / 960;
    for (y = 0; y < HR_H; y++) {
        const uint32_t *src = g_fb_save + (g_vy + y * g_vh / HR_H) * SCR_W;
        uint32_t *d = &g_hr_alt[y * HR_W + 160];
        for (x = 0; x < 960; x++) {
            uint32_t p = src[cm[x]];
            d[x] = 0xFF000000u | ((((p >> 16) & 255) * 105 / 255) << 16) | ((((p >> 8) & 255) * 105 / 255) << 8) | (((p & 255) * 105 / 255));
        }
    }
}

static void hr_solo_draw(const int *kinds, int nk, int sel, int confirm, int online, const char *note, const int *ex)
{
    int i;
    memcpy(g_hr, g_hr_alt, sizeof g_hr);
    g_hr_on = 1;
    if (confirm >= 0) {
        char t[64];
        const char *b = NULL, *c = NULL;
        uint32_t bc = HC_DIM, cc = HC_DIM;
        if (confirm == MK_RESET) {
            snprintf(t, sizeof t, "¿Reiniciar el juego?");
            if (online) { b = "Se reinicia para los dos"; bc = HC_WARN; } else b = "Lo guardado no se borra";
        } else if (confirm == MK_EXIT) {
            snprintf(t, sizeof t, "¿Salir de la partida?");
            if (online) { b = "Termina la partida para los dos"; bc = HC_WARN; }
        } else if (confirm == MK_SAVE) {
            snprintf(t, sizeof t, "¿Sobrescribir la ranura %d?", g_state_slot + 1);
        } else {
            snprintf(t, sizeof t, "¿Cargar la ranura %d?", g_state_slot + 1);
            b = online ? "Se pierde lo que llevan los dos" : "Se pierde lo que llevas"; bc = HC_WARN;
            if (online) { c = "Se envía al amigo (tarda unos segundos)"; cc = HC_DIM; }
        }
        hr_card(380, 220, 520, 240, 26, 0);
        hr_text(HF_OB19, 640, 290, t, HC_WHITE, "cm", 0);
        if (b) hr_text(HF_MS17, 640, 346, b, bc, "cm", 0);
        if (c) hr_text(HF_MS15, 640, 382, c, cc, "cm", 0);
        {
            HrBtn bt[2] = { { 0, "SÍ" }, { 1, "NO" } };
            hr_btns(bt, 2, NULL);
        }
        return;
    }
    {
        int big = nk > 6;                                         /* v0.3.9: con 7 filas (host online 1 vs 1) se aprietan para que quepan */
        int stp = big ? 48 : nk > 5 ? 58 : 66, y0 = big ? 64 : nk > 5 ? 100 : 130, rh = big ? 44 : 54;     /* v0.3.5: con 6 opciones (TRUCOS) todo sube un poco */
        int h = 104 + (nk - 1) * stp + rh + 50, ty;
        hr_card(430, y0, 420, h, 26, 0);
        hr_text(HF_H1, 640, y0 + 46, "MENÚ", HC_SIL, "cm", 0);
        hr_line(520, y0 + 76, 760, y0 + 76, 3, HC_CY);
        for (i = 0; i < nk; i++) {
            char l[48];
            int y = y0 + 104 + i * stp;
            switch (kinds[i]) {
            case MK_CONT:  snprintf(l, sizeof l, "CONTINUAR"); break;
            case MK_SAVE:  snprintf(l, sizeof l, "GUARDAR ESTADO"); break;
            case MK_LOAD:  snprintf(l, sizeof l, "CARGAR ESTADO%s", ex[g_state_slot] ? "" : " (vacía)"); break;
            case MK_RESET: snprintf(l, sizeof l, "REINICIAR EL JUEGO"); break;
            case MK_CHEATS: snprintf(l, sizeof l, "TRUCOS"); break;
            case MK_GAME:  snprintf(l, sizeof l, "CAMBIAR DE JUEGO"); break;
            case MK_PADS:  snprintf(l, sizeof l, "2 EN MANDO 1: %s", g_pads_menu ? "SÍ" : "NO"); break;
            default:       snprintf(l, sizeof l, "SALIR DE LA PARTIDA"); break;
            }
            hr_card(466, y, 348, rh, 12, i == sel);
            hr_text(i == sel ? HF_OB17 : HF_OM16, 640, y + rh / 2, l, i == sel ? HC_WHITE : HC_SIL, "cm", 0);
        }
        ty = y0 + 104 + (nk - 1) * stp + rh + 28;
        if (note) hr_text(HF_MS15, 640, ty, note, HC_WARN, "cm", 0);
        else if (kinds[sel] == MK_SAVE || kinds[sel] == MK_LOAD) {
            char l[48];
            snprintf(l, sizeof l, "RANURA  %d / %d   (IZQ / DER)", g_state_slot + 1, STATE_SLOTS);
            hr_text(HF_OM13, 640, ty, l, HC_CY, "cm", 0);
        } else if (kinds[sel] == MK_PADS) hr_text(HF_MS14, 640, ty, "Los dos mandos juegan como mando 1 (turnarse)", HC_CY, "cm", 0);
        else if (kinds[sel] == MK_GAME) hr_text(HF_MS14, 640, ty, "Elige otro juego: cambia para los dos", HC_CY, "cm", 0);
        else if (online) hr_text(HF_MS14, 640, ty, "Reiniciar y salir valen para los dos", HC_DIM, "cm", 0);
    }
    {
        HrBtn bt[2] = { { 0, "ACEPTAR" }, { 1, "CERRAR MENÚ" } };
        hr_btns(bt, 2, NULL);
    }
}


/* v1.9.1: menu de R2.
 *   SOLO:   CONTINUAR / GUARDAR ESTADO / CARGAR ESTADO / REINICIAR EL JUEGO / SALIR DE LA PARTIDA
 *   ONLINE: CONTINUAR / REINICIAR EL JUEGO / SALIR DE LA PARTIDA (reiniciar y salir valen para los dos; sin estados)
 * Reiniciar, salir, cargar y sobreescribir piden confirmar con X.
 * Devuelve 0 = seguir jugando, 1 = salir, 2 = reiniciar, 10+n = guardar en la ranura n, 20+n = cargar la ranura n (n = 0..2). */
/* v0.3.2: al cerrar el menu R3 (p. ej. la X de "si, cargar estado"), los BOTONES que sigan apretados no llegan al juego hasta
 * soltarlos (si no, el personaje salta al volver). Las flechas no se bloquean. Es solo entrada local: la red no cambia. */
static uint16_t g_swallow[2];
static int      g_swallow_arm;             /* bit 0 = mando 1, bit 1 = mando 2: armar en la proxima lectura */
static uint16_t swallow_filter(int port, uint16_t b)
{
    int p = port ? 1 : 0;
    if (g_swallow_arm & (1 << p)) { g_swallow[p] = (uint16_t)(b & ~(NB_UP | NB_DOWN | NB_LEFT | NB_RIGHT)); g_swallow_arm &= ~(1 << p); }
    g_swallow[p] &= b;
    return (uint16_t)(b & ~g_swallow[p]);
}

static int solo_menu_inner(int online, int host_states);
static int solo_menu(int online, int host_states)
{
    int r = solo_menu_inner(online, host_states);
    g_swallow_arm = 3;                      /* v0.3.2: al cerrar el menu, los botones que sigan apretados no llegan al juego */
    return r;
}
static int solo_menu_inner(int online, int host_states)
{
    int kinds[9], nk = 0, sel = 0, r = -1, confirm = -1, x, y, i;
    char cnote[64];
    int st = !online || host_states;          /* v0.2.7: online, solo el HOST ve guardar/cargar estado */
    uint32_t ka = now_ms();
    int ex[STATE_SLOTS];
    const char *note = NULL;
    kinds[nk++] = MK_CONT;
    if (st) { kinds[nk++] = MK_SAVE; kinds[nk++] = MK_LOAD; }
    if (!online && hr_usable()) kinds[nk++] = MK_CHEATS;     /* v0.3.5: trucos solo en SOLO (y con los menus nuevos) */
    if (online && host_states) kinds[nk++] = MK_GAME;          /* v0.3.9: cambiar de juego (solo el host, 1 vs 1 y 2 vs 2) */
    if (online && host_states && g_pads_menu >= 0) kinds[nk++] = MK_PADS;   /* v0.3.9: 2 EN MANDO 1 (solo el host, solo 1 vs 1) */
    kinds[nk++] = MK_RESET; kinds[nk++] = MK_EXIT;
    for (i = 0; i < STATE_SLOTS; i++) ex[i] = st ? state_exists(i) : 0;
    memcpy(g_fb_save, g_fb, sizeof g_fb);
    if (hr_usable()) hr_alt_build();
    g_stage = "menu-solo";
    ui_prime();
    while (g_running && r < 0) {
        uint16_t e;
        int k;
        pump();
        if (online && g_net >= 0 && (uint32_t)(now_ms() - ka) >= 2000) {
            /* v0.2.7: con el menu abierto el otro lado esperaria mi entrada; un "sigo aqui" cada 2 s evita que se rinda a los 15 s */
            Msg kp;
            memset(&kp, 0, sizeof kp);
            kp.type = M_PING;
            net_send(&kp);
            ka = now_ms();
        }
        e = ui_edges();
        if (confirm >= 0) {
            if (e & UI_OK) {
                if (confirm == MK_RESET) r = 2;
                else if (confirm == MK_EXIT) r = 1;
                else if (confirm == MK_SAVE) r = 10 + g_state_slot;
                else r = 20 + g_state_slot;
            } else if (e & UI_CANCEL) confirm = -1;
        } else {
            if (e & UI_UP)   { sel = (sel + nk - 1) % nk; note = NULL; }
            if (e & UI_DOWN) { sel = (sel + 1) % nk; note = NULL; }
            k = kinds[sel];
            if ((k == MK_SAVE || k == MK_LOAD) && (e & (UI_LEFT | UI_RIGHT))) {
                g_state_slot = (g_state_slot + ((e & UI_RIGHT) ? 1 : STATE_SLOTS - 1)) % STATE_SLOTS;
                note = NULL;
            }
            if (e & UI_CANCEL) r = 0;
            else if (e & (UI_OK | UI_START)) {
                if (k == MK_CONT) r = 0;
                else if (k == MK_CHEATS) { cheats_menu(cnote, sizeof cnote); note = cnote[0] ? cnote : NULL; ui_prime(); }
                else if (k == MK_SAVE) { if (ex[g_state_slot]) confirm = MK_SAVE; else r = 10 + g_state_slot; }
                else if (k == MK_LOAD) { if (ex[g_state_slot]) confirm = MK_LOAD; else note = "ESA RANURA ESTA VACIA"; }
                else if (k == MK_GAME) r = 3;
                else if (k == MK_PADS) r = 4;
                else confirm = k;
            }
        }
if (hr_usable()) {
            hr_solo_draw(kinds, nk, sel, confirm, online, note, ex);
        } else {
                for (y = 46; y < 198; y++)
            for (x = 20; x < 236; x++)
                g_fb[y * SCR_W + x] = (y < 48 || y >= 196 || x < 22 || x >= 234) ? 0xFFFFFFFF : 0xFF101838;
        if (confirm >= 0) {
            char l[40];
            if (confirm == MK_RESET) {
                ui_center(88, "REINICIAR EL JUEGO?", 1, 0xFFFFFFFF);
                ui_center(108, online ? "SE REINICIA PARA LOS DOS" : "LO GUARDADO NO SE BORRA", 1, online ? 0xFFFFC040 : 0xFFC0C0FF);
            } else if (confirm == MK_EXIT) {
                ui_center(88, "SALIR DE LA PARTIDA?", 1, 0xFFFFFFFF);
                if (online) ui_center(108, "TERMINA LA PARTIDA PARA LOS DOS", 1, 0xFFFFC040);
            } else if (confirm == MK_SAVE) {
                snprintf(l, sizeof l, "SOBREESCRIBIR LA RANURA %d?", g_state_slot + 1);
                ui_center(88, l, 1, 0xFFFFFFFF);
            } else {
                snprintf(l, sizeof l, "CARGAR LA RANURA %d?", g_state_slot + 1);
                ui_center(88, l, 1, 0xFFFFFFFF);
                ui_center(108, online ? "SE PIERDE LO QUE LLEVAN LOS DOS" : "SE PIERDE LO QUE LLEVAS", 1, 0xFFFFC040);
                if (online) ui_center(120, "SE ENVIA AL AMIGO (TARDA UNOS SEGUNDOS)", 1, 0xFFC0C0FF);
            }
            ui_center(136, "X: SI      O: NO", 1, 0xFFFFD040);
        } else {
            ui_center(56, "MENU", 1, 0xFFFFD040);
            for (i = 0; i < nk; i++) {
                char l[48];
                switch (kinds[i]) {
                case MK_CONT:  snprintf(l, sizeof l, "%s", "CONTINUAR"); break;
                case MK_SAVE:  snprintf(l, sizeof l, "GUARDAR ESTADO < %d >", g_state_slot + 1); break;
                case MK_LOAD:  snprintf(l, sizeof l, "CARGAR ESTADO < %d >%s", g_state_slot + 1, ex[g_state_slot] ? "" : " (VACIA)"); break;
                case MK_RESET: snprintf(l, sizeof l, "%s", "REINICIAR EL JUEGO"); break;
                case MK_CHEATS: snprintf(l, sizeof l, "%s", "TRUCOS"); break;
                case MK_GAME:  snprintf(l, sizeof l, "%s", "CAMBIAR DE JUEGO"); break;
                case MK_PADS:  snprintf(l, sizeof l, "2 EN MANDO 1: %s", g_pads_menu ? "SI" : "NO"); break;
                default:       snprintf(l, sizeof l, "%s", "SALIR DE LA PARTIDA"); break;
                }
                {
                    char l2[56];
                    snprintf(l2, sizeof l2, "%s %s", i == sel ? ">" : " ", l);
                    ui_center((nk > 6 ? 68 : 76) + i * (nk > 6 ? 13 : 16), l2, 1, i == sel ? 0xFFFFFFFF : 0xFF8080A0);
                }
            }
            if (note) ui_center(158, note, 1, 0xFFFFC040);
            ui_center(172, "ARRIBA/ABAJO + X   O: SEGUIR", 1, 0xFF8080A0);
            if (kinds[sel] == MK_SAVE || kinds[sel] == MK_LOAD) ui_center(184, "IZQ/DER: CAMBIAR DE RANURA", 1, 0xFF8080A0);
            else if (kinds[sel] == MK_PADS) ui_center(184, "LOS DOS MANDOS JUEGAN COMO MANDO 1", 1, 0xFF8080A0);
            else if (kinds[sel] == MK_GAME) ui_center(184, "ELIGE OTRO JUEGO: CAMBIA PARA LOS DOS", 1, 0xFF8080A0);
            else if (online) ui_center(184, "REINICIAR Y SALIR: PARA LOS DOS", 1, 0xFF8080A0);
        }
}
                present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    memcpy(g_fb, g_fb_save, sizeof g_fb);
    g_stage = "juego";
    return r < 0 ? 0 : r;
}

/* role: 0 = host (P1), 1 = cliente (P2), -1 = local directo (2 mandos),
 *       -2 = referencia de pruebas: local con el mismo retraso D     */
/* v1.9: info de red en partida (solo dibujo; no toca la red). Mide cuanto tarda cada cuadro: si el juego tiene que
 * esperar al otro lado, el cuadro tarda mas de 24 ms (a 60 cuadros por segundo lo normal son 17 ms). */
static uint32_t g_ni_last, g_ni_t0, g_ni_n, g_ni_stall, g_ni_fps, g_ni_st;

static void netinfo_tick(void)
{
    uint32_t now = now_ms();
    if (g_ni_last && now - g_ni_last > 24 && now - g_ni_last < 1000) g_ni_stall++;   /* >1 s = menu abierto, no cuenta */
    g_ni_last = now;
    g_ni_n++;
    if (g_ni_t0 == 0 || now - g_ni_t0 >= 1000) {
        if (g_ni_t0) { g_ni_fps = g_ni_n; g_ni_st = g_ni_stall; }
        g_ni_n = 0; g_ni_stall = 0; g_ni_t0 = now;
    }
}

static int netinfo_show(uint32_t frame)
{
    if (g_desyncs) return 1;                 /* el aviso rojo de desync siempre sale */
    if (g_netinfo == 2) return 0;
    if (g_netinfo == 1) return 1;
    return frame < 300;                      /* por defecto: como siempre, los primeros ~5 s */
}

/* v1.9.1: reinicios sincronizados. Quien pide reiniciar manda M_RESET con frame = F (= su cuadro actual + D) ANTES de su
 * entrada de ese cuadro; por el orden del TCP el otro lado lo lee antes de poder pasar del cuadro F, asi los dos llaman a
 * retro_reset() justo antes de emular el cuadro F. Si piden los dos a la vez, cada reinicio tiene su propio F. */
#define RST_MAX 4
static void rst_add(uint32_t *rst, uint32_t f)
{
    int k;
    for (k = 0; k < RST_MAX; k++) if (rst[k] == f) return;
    for (k = 0; k < RST_MAX; k++) if (rst[k] == NO_FRAME) { rst[k] = f; return; }
}
static int rst_due(uint32_t *rst, uint32_t frame)
{
    int k, due = 0;
    for (k = 0; k < RST_MAX; k++) if (rst[k] == frame) { rst[k] = NO_FRAME; due = 1; }
    return due;
}
#ifdef NESNET_HOST
static uint32_t g_ref_reset[2] = { NO_FRAME, NO_FRAME };   /* pruebas: cuadros en que la referencia reinicia (NESNET_RESET_REF=a,b) */
#endif

/* ------------------------------------------------------------------ */
/* v0.3.9: CAMBIAR DE JUEGO en partida online (solo el HOST, 1 vs 1 y 2 vs 2). Mismo esquema que NesNet/Katari:            */
/* el host elige en el selector (sin cargar nada), pregunta al amigo por CRC32+tamano; si lo tiene, manda el corte S =      */
/* cuadro + D + 1 y los dos salen del bucle en ese mismo cuadro, intercambian marca de fin y cargan la ROM nueva.          */
/* ------------------------------------------------------------------ */
enum { GM_ASK = 1, GM_HAVE, GM_MISS, GM_GO, GM_MARK };
typedef struct {
    int      asked;      /* host: ya mando la pregunta y espera la respuesta */
    uint32_t asked_ms;   /* host: cuando la mando */
    int      have;       /* el que se une: ya contesto que si tiene la ROM */
    uint32_t go;         /* cuadro del corte (NO_FRAME = ninguno) */
    int      mark_rx;    /* ya llego la marca GM_MARK del otro lado */
} GameSw;
static GameSw   g_gsw;
static char     g_sw_name[ROM_NAMELEN];   /* ROM nueva: nombre del archivo en roms/ */
static uint32_t g_sw_crc, g_sw_size;
static int      g_sw_pending;             /* 1 = el bucle termino por un cambio de juego */
static char     g_pick_name[ROM_NAMELEN]; /* resultado de ui_rom_select(1) */
static uint32_t g_pick_crc, g_pick_size;
static void ui_show(const char *l1, const char *l2, const char *l3);
static int  ui_rom_select(int pick_only);

/* Busca en USRDIR/roms la ROM con ese CRC32 y tamano (los dos son de la ROM ya decodificada, sin cabecera de copiador ni zip) */
static int rom_find_crc(uint32_t crc, uint32_t size, char *name_out)
{
    int i;
    roms_scan();
    for (i = 0; i < g_nroms; i++) {
        uint8_t *b = NULL;
        size_t bs = 0;
        char rp[420];
        uint32_t c;
        if (g_roms[i].has_crc && g_roms[i].crc != crc) continue;
        snprintf(rp, sizeof rp, "%s/roms/%s", g_dir, g_roms[i].name);
        if (!read_rom_file(rp, &b, &bs, NULL, 0)) continue;
        c = snes_crc(b, bs);
        free(b);
        g_roms[i].crc = c; g_roms[i].has_crc = 1;
        if (c == crc && (uint32_t)bs == size) { snprintf(name_out, ROM_NAMELEN, "%s", g_roms[i].name); return 1; }
    }
    return 0;
}

/* Atiende un M_GAME que llega durante la partida. 0 = fallo al mandar la respuesta (se trata como conexion caida) */
static int gsw_on_msg(const Msg *m, int role, uint32_t frame, int D)
{
    Msg r;
    memset(&r, 0, sizeof r);
    r.type = M_GAME;
    if (role == 1 && m->a == GM_ASK) {
        char nm[ROM_NAMELEN];
        r.v1 = m->v1;
        if (g_gsw.go == NO_FRAME && rom_find_crc(m->v1, m->v2, nm)) {
            snprintf(g_sw_name, sizeof g_sw_name, "%s", nm);
            g_sw_crc = m->v1; g_sw_size = m->v2; g_gsw.have = 1;
            r.a = GM_HAVE;
            logf_("cambio de juego: tengo la ROM %s (crc32 %08X)", nm, (unsigned)m->v1);
        } else {
            r.a = GM_MISS;
            logf_("cambio de juego: NO tengo la ROM (crc32 %08X)", (unsigned)m->v1);
        }
        return net_send(&r);
    }
    if (role == 0 && m->a == GM_HAVE && g_gsw.asked && m->v1 == g_sw_crc) {
        uint32_t S = frame + (uint32_t)D + 1;
        g_gsw.asked = 0; g_gsw.go = S;
        r.a = GM_GO; r.frame = S; r.v1 = g_sw_crc;
        logf_("cambio de juego: el amigo tiene la ROM; los dos cambian a %s en el frame %u (ahora %u)", g_sw_name, (unsigned)S, (unsigned)frame);
        return net_send(&r);
    }
    if (role == 0 && m->a == GM_MISS && g_gsw.asked && m->v1 == g_sw_crc) {
        g_gsw.asked = 0;
        toast("TU AMIGO NO TIENE ESA ROM");
        logf_("cambio de juego: el amigo NO tiene la ROM %s", g_sw_name);
        return 1;
    }
    if (m->a == GM_MARK) { g_gsw.mark_rx = 1; return 1; }
    if (role == 1 && m->a == GM_GO && g_gsw.have && m->v1 == g_sw_crc) {
        g_gsw.have = 0; g_gsw.go = m->frame;
        logf_("cambio de juego: el host manda cambiar a %s en el frame %u (ahora %u)", g_sw_name, (unsigned)m->frame, (unsigned)frame);
        return 1;
    }
    return 1;
}

/* Host: abre el selector de juegos y, si elige uno distinto del actual, le pregunta al amigo. 0 = fallo al mandar */
static int gsw_ask_host(void)
{
    Msg q;
    if (g_gsw.asked || g_gsw.go != NO_FRAME) { toast("ESPERA: YA SE LE PREGUNTO"); return 1; }
    if (!ui_rom_select(1)) return 1;                              /* volvio sin elegir */
    if (g_pick_crc == g_romcrc) { toast("YA ESTAS CON ESE JUEGO"); return 1; }
    snprintf(g_sw_name, sizeof g_sw_name, "%s", g_pick_name);
    g_sw_crc = g_pick_crc; g_sw_size = g_pick_size;
    memset(&q, 0, sizeof q);
    q.type = M_GAME; q.a = GM_ASK; q.v1 = g_sw_crc; q.v2 = g_sw_size;
    g_gsw.asked = 1; g_gsw.asked_ms = now_ms();
    toast("PREGUNTANDO A TU AMIGO...");
    logf_("cambio de juego: pregunto por %s (%u bytes, crc32 %08X)", g_sw_name, (unsigned)g_sw_size, (unsigned)g_sw_crc);
    return net_send(&q);
}

/* Tras salir del bucle por un cambio de juego, en las DOS consolas: marca de fin, ROM nueva y comprobacion de CRC32 */
static int game_switch_apply(void)
{
    Msg m;
    uint32_t t0 = now_ms();
    int i;
    ui_show("CAMBIANDO DE JUEGO...", g_sw_name, NULL);
    memset(&m, 0, sizeof m); m.type = M_GAME; m.a = GM_MARK;
    if (!net_send(&m)) { g_err = "SE PERDIO LA CONEXION"; return 0; }
    while (!g_gsw.mark_rx) {
        int r = net_recv(&m, 100);
        if (r < 0) { g_err = "SE PERDIO LA CONEXION"; return 0; }
        if (r > 0) {
            if (m.type == M_GAME && m.a == GM_MARK) break;
            if (m.type == M_QUIT) { g_err = "EL AMIGO SALIO DE LA PARTIDA"; return 0; }
            continue;
        }
        if (!g_running) return 0;
        if (now_ms() - t0 > 15000) { g_err = "EL AMIGO NO RESPONDE (15 S)"; return 0; }
    }
    for (i = 0; i < g_nroms; i++) if (!strcmp(g_roms[i].name, g_sw_name)) break;
    if (i >= g_nroms) { roms_scan(); for (i = 0; i < g_nroms; i++) if (!strcmp(g_roms[i].name, g_sw_name)) break; }
    if (i >= g_nroms || !rom_load(i)) { g_err = "NO PUDE CARGAR LA ROM NUEVA"; return 0; }
    if (g_romcrc != g_sw_crc) { g_err = "LA ROM NO ES LA DEL AMIGO"; return 0; }
    snprintf(g_last_rom, sizeof g_last_rom, "%s", g_rom_name);
    opts_save();
    g_toast_n = 0;
    logf_("cambio de juego: listo, ROM nueva %s (crc32 %08X)", g_rom_name, (unsigned)g_romcrc);
    return 1;
}


/* ------------------------------------------------------------------ */
/* Bucle de partida (SOLO y 2 vs 2)                                    */
/* Cada consola manda en un solo mensaje sus 2 mandos (v3: 16 bits bajos = mando 1 de esa consola, 16 altos = mando 2).  */
/* Host: jugadores 1 y 2. El que se une: jugadores 3 y 4.                                                              */
/* ------------------------------------------------------------------ */
static uint32_t local_bits_pair(int role, uint32_t frame)
{
#ifdef NESNET_HOST
    int base = role == 1 ? 2 : 0;           /* pruebas: host = jugadores 0 y 1, cliente = jugadores 2 y 3 */
    return (uint32_t)swallow_filter(0, script_input(base, frame)) | ((uint32_t)swallow_filter(1, script_input(base + 1, frame)) << 16);
#else
    (void)role; (void)frame;
    return (uint32_t)swallow_filter(0, pad_nes_bits(0)) | ((uint32_t)swallow_filter(1, pad_nes_bits(1)) << 16);
#endif
}

/* role: 0 = host (P1+P2), 1 = el que se une (P3+P4), -1 = SOLO (2 mandos locales, sin red),
 *       -2 = referencia de pruebas: 4 jugadores locales con retraso D */
static int session_loop(int role, int D, uint32_t maxframes)
{
    uint32_t loc[RING], rem[RING];
    uint8_t  have[RING];
    uint32_t mine_f[RING], mine_c[RING], rem_f[RING], rem_c[RING];
    uint32_t frame = 0, last_rx = now_ms();
    uint32_t rst[RST_MAX];
    int i, ended_ok = 1, peer_gone = 0, peer_quit = 0, user_exit = 0;
    int pad_on = 0, pad_next = 0;             /* v0.3.9: "2 EN MANDO 1" aplicado / pedido por el host (solo 1 vs 1) */
    uint32_t pad_F = NO_FRAME; int pad_val = 0;
    char ov[64];
    /* v0.2.7: estado guardado pendiente de cargar en el cuadro st_in_F (el host lo lee de su ranura; el invitado lo recibe por red) */
    uint8_t *st_in = NULL;
    size_t st_in_n = 0;
    uint32_t st_in_F = NO_FRAME;
    const char *stage0;

    memset(loc, 0, sizeof loc); memset(rem, 0, sizeof rem); memset(have, 0, sizeof have);
    for (i = 0; i < RING; i++) { mine_f[i] = NO_FRAME; rem_f[i] = NO_FRAME; mine_c[i] = rem_c[i] = 0; }
    for (i = 0; i < RST_MAX; i++) rst[i] = NO_FRAME;
    memset(&g_gsw, 0, sizeof g_gsw); g_gsw.go = NO_FRAME; g_sw_pending = 0;      /* v0.3.9: cambio de juego */
    g_pads_menu = (role == 0 && g_one) ? 0 : -1;                                  /* v0.3.9: 2 EN MANDO 1 siempre empieza apagado */
    if (role >= 0) for (i = 0; i < D; i++) have[i] = 1;

    g_run_hash = 2166136261u; g_frames_done = 0; g_desyncs = 0; g_first_desync = NO_FRAME;
    g_stage = role == 0 ? "juego-host" : role == 1 ? "juego-cliente" : role == -1 ? "juego-solo" : "juego-ref";
    stage0 = g_stage;
    g_hash_on = (role != -1);               /* v0.2.2: el hash por imagen solo se calcula online (o en la sesion de referencia) */
    g_ingame = 1;                           /* v0.2.6: desde aqui la imagen usa la pantalla elegida en OPCIONES */
    logf_("sesion: rol=%d hash_por_imagen=%s", role, g_hash_on ? "si" : "no (solo)");
    pf_window_reset();
    sk_reset();

#define COMPARE(f) do { uint32_t _f = (f); \
        if (mine_f[_f % RING] == _f && rem_f[_f % RING] == _f && \
            mine_c[_f % RING] != rem_c[_f % RING]) { \
            if (!g_desyncs) { g_first_desync = _f; logf_("DESYNC en frame %u", (unsigned)_f); } \
            g_desyncs++; \
            mine_f[_f % RING] = NO_FRAME; } } while (0)

    (void)exit_pressed(1, 0);               /* ignora un R2 que siga apretado desde antes */
    (void)shot_pressed(1, 0); g_shot_req = 0;          /* v0.3.5: lo mismo con L2 (captura) */
    if (role == -1) cheats_session_start();           /* v0.3.5: trucos solo en SOLO */
    else if (g_cht_applied) { retro_cheat_reset(); g_cht_applied = 0; }   /* (no deberia pasar: al salir de SOLO ya se quitan) */

    while (g_running && (maxframes == 0 || frame < maxframes)) {
        uint16_t p1, p2, p3, p4;
        unsigned long long tf0 = now_us(), tfp;
        pump();
        tfp = now_us();
        pf_pump_cur = tfp - tf0;
        /* v0.3.9: cambio de juego: llego el cuadro de corte (se mira ANTES de mandar la entrada de este cuadro) */
        if (g_gsw.go != NO_FRAME && frame >= g_gsw.go) { g_sw_pending = 1; goto out; }
        if (g_gsw.asked && now_ms() - g_gsw.asked_ms > 20000) { g_gsw.asked = 0; toast("TU AMIGO NO RESPONDIO"); logf_("cambio de juego: sin respuesta del amigo (20 s)"); }

        /* R3 del mando 1 de esta consola abre el menu: SOLO = continuar / guardar y cargar estado / reiniciar / salir;
         * online = continuar / reiniciar / salir (reiniciar y salir valen para los dos). Se mira antes de mandar la
         * entrada de este cuadro; si el menu sigue abierto, el otro lado simplemente espera como siempre. */
        if (role != -2 && shot_pressed(0, frame)) g_shot_req = 1;        /* v0.3.5: L2 = captura (se toma despues de emular este cuadro) */
        if (role != -2 && exit_pressed(0, frame) && !(st_in && st_in_F > frame)) {   /* v0.2.7: con un estado por cargarse en unos cuadros no se abre el menu */
            int xr = solo_menu(role >= 0, role == 0);
            if (xr == 1) { user_exit = 1; logf_("salida pedida por el jugador (R2) en frame %u", (unsigned)frame); goto out; }
            if (xr == 4 && role == 0 && g_one) {                 /* v0.3.9: "2 EN MANDO 1" (solo el host): los dos lo aplican en el cuadro F */
                Msg rq;
                uint32_t F = frame + (uint32_t)D;
                pad_next = !pad_next;
                memset(&rq, 0, sizeof rq); rq.type = M_PADS; rq.frame = F; rq.v1 = (uint32_t)pad_next;
                if (!peer_gone && !net_send(&rq)) peer_gone = 1;
                pad_F = F; pad_val = pad_next; g_pads_menu = pad_next;
                logf_("2 en mando 1: %s pedido en el frame %u; los dos lo aplican en el frame %u", pad_next ? "ACTIVADO" : "DESACTIVADO", (unsigned)frame, (unsigned)F);
            }
            if (xr == 3 && role == 0) { if (!gsw_ask_host()) peer_gone = 1; }       /* v0.3.9: cambiar de juego (solo el host) */
            if (xr == 2) {
                if (role >= 0) {
                    Msg rq;
                    uint32_t F = frame + (uint32_t)D;
                    memset(&rq, 0, sizeof rq); rq.type = M_RESET; rq.frame = F;
                    if (!peer_gone && !net_send(&rq)) peer_gone = 1;
                    rst_add(rst, F);
                    logf_("reinicio pedido por el jugador (R2) en frame %u: los dos reinician en el frame %u", (unsigned)frame, (unsigned)F);
                } else {
                    retro_reset();
                    logf_("juego reiniciado por el jugador (R2) en frame %u", (unsigned)frame);
                }
            } else if (xr >= 10 && xr < 10 + STATE_SLOTS && (role == -1 || role == 0)) {   /* v0.2.7: el host tambien guarda en ONLINE (solo escribe su ranura: no toca la partida) */
                char tb[40];
                snprintf(tb, sizeof tb, state_save(xr - 10) ? "ESTADO GUARDADO EN RANURA %d" : "NO SE PUDO GUARDAR (RANURA %d)", xr - 9);
                toast(tb);
            } else if (xr >= 20 && xr < 20 + STATE_SLOTS && role == -1) {
                char tb[40];
                int lr = state_load(xr - 20);
                snprintf(tb, sizeof tb, lr > 0 ? "ESTADO CARGADO: RANURA %d" : "NO SE PUDO CARGAR (RANURA %d)", xr - 19);
                toast(tb);
            } else if (xr >= 20 && xr < 20 + STATE_SLOTS && role == 0) {
                /* v0.2.7: el host carga un estado EN ONLINE. Se lo manda al invitado (M_STATE + datos) ANTES de su entrada de este cuadro y los
                 * dos lo cargan justo antes de emular el cuadro F = frame + D (mismo truco que el reinicio sincronizado). Mientras llegan
                 * los datos los dos esperan (el juego se detiene unos segundos); no se pierde ni se adelanta ningun cuadro. */
                uint8_t *sb = NULL;
                size_t sn = 0;
                char tb[40];
                if (!state_read(xr - 20, &sb, &sn)) {
                    snprintf(tb, sizeof tb, "NO SE PUDO CARGAR (RANURA %d)", xr - 19);
                    toast(tb);
                } else {
                    uint32_t F = frame + (uint32_t)D, t0 = now_ms();
                    Msg rq;
                    memset(&rq, 0, sizeof rq);
                    rq.type = M_STATE; rq.frame = F; rq.v1 = (uint32_t)sn; rq.v2 = crc32_buf(sb, sn);
                    g_stage = "enviando-estado";
                    if (!peer_gone && (!net_send(&rq) || !net_send_raw(sb, sn))) peer_gone = 1;
                    g_stage = stage0;
                    logf_("estado: ranura %d (%u bytes, crc %08X) enviado en %u ms; los dos lo cargan en el frame %u (pedido en el %u)",
                          xr - 19, (unsigned)sn, (unsigned)rq.v2, (unsigned)(now_ms() - t0), (unsigned)F, (unsigned)frame);
                    free(st_in);
                    st_in = sb; st_in_n = sn; st_in_F = F;
                }
            }
            last_rx = now_ms();
            pf_cur_reset(); tf0 = now_us();       /* el tiempo con el menu abierto no cuenta */
            sk_reset();
        }

        if (role == -1) {
            uint32_t b = local_bits_pair(0, frame);
            p1 = (uint16_t)(b & 0xFFFF); p2 = (uint16_t)(b >> 16); p3 = p4 = 0;
        } else if (role == -2) {
#ifdef NESNET_HOST
            uint32_t f0 = frame >= (uint32_t)D ? frame - (uint32_t)D : 0;
            int ok0 = frame >= (uint32_t)D;
            p1 = ok0 ? script_input(0, f0) : 0;
            p2 = ok0 ? script_input(1, f0) : 0;
            p3 = ok0 ? script_input(2, f0) : 0;
            p4 = ok0 ? script_input(3, f0) : 0;
#else
            p1 = p2 = p3 = p4 = 0;           /* la referencia solo existe en la version de pruebas (PC) */
#endif
        } else {
            Msg m;
            uint32_t tgt = frame + (uint32_t)D;
            uint32_t bits = local_bits_pair(role, frame);
            unsigned long long tn0 = now_us();
            loc[tgt % RING] = bits;

            memset(&m, 0, sizeof m);
            m.type = M_INPUT; m.v3 = bits; m.frame = tgt;
            if (frame > 0) { m.v1 = frame - 1; m.v2 = mine_c[(frame - 1) % RING]; } else { m.v1 = NO_FRAME; }
            if (!peer_gone && !net_send(&m)) peer_gone = 1;   /* lo decide el bucle de espera */

            for (;;) {
                int r;
                if (peer_gone) {
                    /* el otro lado cerro: seguimos solo mientras queden entradas ya recibidas */
                    if (have[frame % RING]) break;
                    g_err = peer_quit ? "EL AMIGO SALIO DE LA PARTIDA" : "SE PERDIO LA CONEXION";
                    ended_ok = 0; goto out;
                }
                r = net_recv(&m, have[frame % RING] ? 0 : 100);
                if (r < 0) { if (!g_running) goto out; peer_gone = 1; continue; }
                if (r == 0) {
                    if (have[frame % RING]) break;
                    if (!g_running) goto out;
                    if (now_ms() - last_rx > 15000) { g_err = "EL AMIGO NO RESPONDE (15 S)"; ended_ok = 0; goto out; }
                    continue;
                }
                last_rx = now_ms();
                if (m.type == M_INPUT) {
                    rem[m.frame % RING] = m.v3;
                    have[m.frame % RING] = 1;
                    if (m.v1 != NO_FRAME) { rem_f[m.v1 % RING] = m.v1; rem_c[m.v1 % RING] = m.v2; COMPARE(m.v1); }
                } else if (m.type == M_STATE) {
                    /* v0.2.7: el host manda un estado guardado: lo recibo entero y lo cargo en el cuadro m.frame (nunca se pasa de largo:
                     * no puedo emular m.frame sin la entrada del host, que viene DESPUES de este mensaje). Si algo no cuadra, se termina
                     * la partida con aviso: cargar el estado en un solo lado la desincronizaria. */
                    uint8_t *sb;
                    if (m.v1 == 0 || m.v1 > STATE_MAX || (size_t)m.v1 != retro_serialize_size() || m.frame < frame) {
                        g_err = "ESTADO DEL HOST NO VALIDO"; ended_ok = 0; goto out;
                    }
                    sb = (uint8_t *)malloc(m.v1);
                    if (!sb) { g_err = "SIN MEMORIA PARA EL ESTADO"; ended_ok = 0; goto out; }
                    g_stage = "recibiendo-estado";
                    if (!net_recv_raw(sb, m.v1)) { free(sb); if (!g_running) goto out; peer_gone = 1; continue; }
                    g_stage = stage0;
                    if (crc32_buf(sb, m.v1) != m.v2) { free(sb); g_err = "ESTADO RECIBIDO CON ERRORES"; ended_ok = 0; goto out; }
                    free(st_in);
                    st_in = sb; st_in_n = m.v1; st_in_F = m.frame;
                    last_rx = now_ms();
                    logf_("estado recibido del host: %u bytes, crc %08X; lo cargo en el frame %u (voy en el %u)", (unsigned)m.v1, (unsigned)m.v2, (unsigned)m.frame, (unsigned)frame);
                } else if (m.type == M_RESET) {
                    rst_add(rst, m.frame);
                } else if (m.type == M_PADS) {                      /* v0.3.9: el host cambia "2 EN MANDO 1" */
                    pad_F = m.frame; pad_val = m.v1 ? 1 : 0;
                } else if (m.type == M_GAME) {                      /* v0.3.9: cambio de juego */
                    if (!gsw_on_msg(&m, role, frame, D)) peer_gone = 1;
                } else if (m.type == M_QUIT) {
                    peer_quit = 1; peer_gone = 1;
                }
                if (g_gsw.go != NO_FRAME && frame >= g_gsw.go) { g_sw_pending = 1; goto out; }   /* el corte llego mientras esperaba */
            }
            pf_net_cur = now_us() - tn0;
            have[frame % RING] = 0;
            {
                uint32_t mine = loc[frame % RING], theirs = rem[frame % RING];
                uint32_t hb = (role == 0) ? mine : theirs;      /* mandos del host */
                uint32_t cb = (role == 0) ? theirs : mine;      /* mandos del que se une */
                if (g_one && pad_F == frame) {                  /* v0.3.9: mismo cuadro en los dos lados */
                    pad_on = pad_val; pad_F = NO_FRAME;
                    toast(pad_on ? "2 EN MANDO 1: ACTIVADO" : "2 EN MANDO 1: DESACTIVADO");
                    logf_("2 en mando 1 %s en el frame %u", pad_on ? "activado" : "desactivado", (unsigned)frame);
                }
                if (g_one && pad_on) {                          /* v0.3.9: los dos mandos mueven el puerto izquierdo (se juntan los botones) */
                    p1 = (uint16_t)((hb | cb) & 0xFFFF); p2 = 0;
                    p3 = p4 = 0;
                } else if (g_one) {                                    /* v0.2: 1 vs 1: host = mando 1 (puerto 1), el que se une = mando 2 (puerto 2) */
                    p1 = (uint16_t)(hb & 0xFFFF); p2 = (uint16_t)(cb & 0xFFFF);
                    p3 = p4 = 0;
                } else {
                    p1 = (uint16_t)(hb & 0xFFFF); p2 = (uint16_t)(hb >> 16);
                    p3 = (uint16_t)(cb & 0xFFFF); p4 = (uint16_t)(cb >> 16);
                }
            }
        }

        /* reinicio sincronizado (o, en las pruebas de PC, el de la referencia) justo antes de emular este cuadro */
        {
            int due = rst_due(rst, frame);
#ifdef NESNET_HOST
            if (role == -2 && (frame == g_ref_reset[0] || frame == g_ref_reset[1])) due = 1;
#endif
            if (due) { retro_reset(); logf_("reinicio aplicado en el frame %u", (unsigned)frame); }
        }
        if (st_in && st_in_F == frame) {                  /* v0.2.7: estado del host (el mismo bloque en los dos lados) justo antes de este cuadro */
            int okl = retro_unserialize(st_in, st_in_n) ? 1 : 0;
            logf_("estado cargado en el frame %u: %u bytes, crc %08X %s", (unsigned)frame, (unsigned)st_in_n, (unsigned)crc32_buf(st_in, st_in_n), okl ? "OK" : "FALLO");
            toast(role == 0 ? (okl ? "ESTADO CARGADO" : "NO SE PUDO CARGAR") : "EL HOST CARGO UN ESTADO");
            free(st_in);
            st_in = NULL; st_in_n = 0; st_in_F = NO_FRAME;
        }

#ifdef NESNET_HOST
        { const char *b = getenv("NESNET_BREAK");        /* prueba: corrompe a proposito un cuadro */
          if (b && role == 1 && frame >= (uint32_t)atoi(b) && frame < (uint32_t)atoi(b) + 30) p3 ^= 0xFFF; }
        { const char *b = getenv("NESNET_BREAK1");       /* v0.3.3 prueba: igual pero en el mando 1 (la ROM de prueba solo lee ese) */
          if (b && role == 1 && frame >= (uint32_t)atoi(b) && frame < (uint32_t)atoi(b) + (getenv("NESNET_BREAKN") ? (uint32_t)atoi(getenv("NESNET_BREAKN")) : 1u)) p1 ^= 0x0F0; }
#endif
        g_hash_now = (frame & 3) == 0;      /* v0.3.3: huella 1 de cada 4 cuadros (las dos PS3 igual) */
        if (!g_hash_now) g_frame_crc = 0;
        g_vid_fresh = 0;
        step_frame4(p1, p2, p3, p4);
        g_hash_now = 1;
        shot_poll();                                                     /* v0.3.6: recoge la captura que se guardaba en el hilo */
        if (g_shot_req && g_vid_fresh) { g_shot_req = 0; shot_do(); }   /* v0.3.5: captura limpia: g_fb todavia no tiene textos */

        mine_f[frame % RING] = frame;
        mine_c[frame % RING] = g_frame_crc;
        if (role >= 0) COMPARE(frame);
        g_run_hash = fnv_u32(g_run_hash, g_frame_crc);

        if (role >= 0 && netinfo_show(frame)) {
            if (g_desyncs) snprintf(ov, sizeof ov, "DESYNC EN FRAME %u", (unsigned)g_first_desync);
            else if (g_netinfo == 1) snprintf(ov, sizeof ov, "%s %s DELAY %d (%dMS) FPS %u TRABAS %u", g_one ? "1V1" : "2V2", g_one ? (role == 0 ? "P1" : "P2") : (role == 0 ? "P1+P2" : "P3+P4"), D, D * 17, (unsigned)g_ni_fps, (unsigned)g_ni_st);
            else snprintf(ov, sizeof ov, "MEGAGENESIS %s  %s  DELAY %d", g_one ? "1V1" : "2V2", g_one ? (role == 0 ? "P1" : "P2") : (role == 0 ? "P1+P2" : "P3+P4"), D);
            ui_text(g_vx + 2, g_vy + 2, ov, 1, g_desyncs ? 0xFFFF4040 : 0xFFFFFFFF);
        }
        if (g_toast_n > 0) { ui_text(g_vx + 4, g_vy + g_vh - 12, g_toast, 1, 0xFFFFFF40); g_toast_n--; }
        {
            /* v0.2.5: si va atrasado, este cuadro no se dibuja (ver sk_should_skip); todo lo demas del cuadro ya se hizo */
            unsigned long long tn = now_us(), part = tn - tf0, tt, idle, wk, drew;
            int skipped;
            part = part > pf_net_cur ? part - pf_net_cur : 0;
            skipped = sk_should_skip(part);
            if (skipped) { g_stage = "ok"; heartbeat(); } else { g_vis_use = 1; present(); g_vis_use = 0; }
            tn = now_us();
            tt = tn - tf0; idle = pf_wait_cur + pf_net_cur;
            wk = tt > idle ? tt - idle : 0;
            drew = pf_draw_cur > pf_wait_cur ? pf_draw_cur - pf_wait_cur : 0;
            sk_account(wk, drew, skipped);
        }
        pf_frame_end(tf0);
        if (role >= 0 && g_netinfo == 1) netinfo_tick();
        frame++;
        g_frames_done = frame;
        if (role == -1 && (frame % 300) == 0) sram_save(0);      /* guardado de bateria cada ~5 s si cambio (solo SOLO) */
    }
out:
    if (g_cht_applied) { retro_cheat_reset(); g_cht_applied = 0; }   /* v0.3.5: se quitan los trucos con el mismo juego cargado */
    shot_wait();                            /* v0.3.6: termina de guardar la captura en curso antes de volver a los menus */
    g_ingame = 0;                           /* v0.2.6: al salir de la partida, los menus vuelven a MENU_SCREEN */
    free(st_in);                            /* v0.2.7: estado pendiente que nunca llego a cargarse */
    st_in = NULL;
    g_pads_menu = -1;                       /* v0.3.9 */
    if (role >= 0 && g_net >= 0 && !g_sw_pending) {       /* v0.3.9: en un cambio de juego no se avisa de salida */
        Msg q; memset(&q, 0, sizeof q); q.type = M_QUIT; net_send(&q);
        if (user_exit) {
            /* vacia lo que el otro lado alcance a mandar (hasta 300 ms o hasta que cierre), para que
             * al cerrar el socket no se pierda el aviso de salida (cerrar con datos sin leer lo descarta) */
            uint32_t t0 = now_ms();
            while (now_ms() - t0 < 300) { if (net_recv(&q, 20) < 0) break; }
        }
    }
#undef COMPARE
#ifdef NESNET_HOST
    if (getenv("NESNET_RAMDUMP")) {            /* prueba: lo que el juego leyo de los mandos (RAM $20-$2F, ver mkrom.py) */
        const uint8_t *ram = (const uint8_t *)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
        if (ram) {
            int k;
            printf("RAM role=%d auto:", role);
            for (k = 0x20; k < 0x30; k++) printf(" %02X", ram[k]);
            printf(" | manual par:");
            for (k = 0x40; k < 0x46; k++) printf(" %02X", ram[k]);
            printf(" impar:");
            for (k = 0x48; k < 0x4E; k++) printf(" %02X", ram[k]);
            printf("\n");
        }
    }
#endif
    return ended_ok;
}

/* ------------------------------------------------------------------ */
/* Interfaz                                                            */
/* ------------------------------------------------------------------ */
static void ui_show(const char *l1, const char *l2, const char *l3);
static void ui_message(const char *l1, const char *l2, int frames);
/* ------------------------------------------------------------------ */
/* v0.3.0: caratulas (PNG propio: inflate + filtros) y pantallas a 1280x720                                          */
/* ------------------------------------------------------------------ */
typedef struct { const uint8_t *s; size_t n, p; uint32_t bb; int bc; uint8_t *o; size_t on, oc; int err; } HrInf;
typedef struct { uint16_t cnt[16]; uint16_t sym[288]; } HrHuf;

static int hr_inf_bits(HrInf *z, int n)
{
    int v;
    while (z->bc < n) {
        if (z->p >= z->n) { z->err = 1; return 0; }
        z->bb |= (uint32_t)z->s[z->p++] << z->bc;
        z->bc += 8;
    }
    v = (int)(z->bb & ((1u << n) - 1u));
    z->bb >>= n; z->bc -= n;
    return v;
}

static void hr_huf_build(HrHuf *h, const uint8_t *len, int n)
{
    int i, off[16];
    memset(h->cnt, 0, sizeof h->cnt);
    for (i = 0; i < n; i++) h->cnt[len[i]]++;
    h->cnt[0] = 0;
    off[1] = 0;
    for (i = 1; i < 15; i++) off[i + 1] = off[i] + h->cnt[i];
    for (i = 0; i < n; i++) if (len[i]) h->sym[off[len[i]]++] = (uint16_t)i;
}

static int hr_huf_dec(HrInf *z, const HrHuf *h)
{
    int code = 0, first = 0, index = 0, len;
    for (len = 1; len <= 15; len++) {
        int count;
        code |= hr_inf_bits(z, 1);
        if (z->err) return -1;
        count = h->cnt[len];
        if (code - count < first) return h->sym[index + (code - first)];
        index += count; first += count; first <<= 1; code <<= 1;
    }
    return -1;
}

static int hr_inf_codes(HrInf *z, const HrHuf *lc, const HrHuf *dc)
{
    static const uint16_t lb[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
    static const uint8_t  le[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
    static const uint16_t db[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
    static const uint8_t  de[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
    for (;;) {
        int sym = hr_huf_dec(z, lc);
        if (sym < 0 || z->err) return 0;
        if (sym < 256) {
            if (z->on >= z->oc) return 0;
            z->o[z->on++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 1;
        } else {
            int len, dist, ds;
            size_t k;
            sym -= 257;
            if (sym >= 29) return 0;
            len = lb[sym] + hr_inf_bits(z, le[sym]);
            ds = hr_huf_dec(z, dc);
            if (ds < 0 || ds >= 30 || z->err) return 0;
            dist = db[ds] + hr_inf_bits(z, de[ds]);
            if (z->err || (size_t)dist > z->on || z->on + (size_t)len > z->oc) return 0;
            for (k = 0; k < (size_t)len; k++) { z->o[z->on] = z->o[z->on - (size_t)dist]; z->on++; }
        }
    }
}

/* zlib: 1 = bien (z->on bytes escritos) */
static int hr_inflate(const uint8_t *src, size_t n, uint8_t *out, size_t cap, size_t *outn)
{
    if (n < 2 || (src[0] & 15) != 8 || ((src[0] << 8) | src[1]) % 31 != 0 || (src[1] & 32)) return 0;
    return hr_inflate_raw(src + 2, n - 2, out, cap, outn);
}
/* v0.3.2: deflate "crudo" (sin la cabecera zlib): lo usan el PNG (via hr_inflate) y las ROMs en .zip. 1 = bien */
static int hr_inflate_raw(const uint8_t *src, size_t n, uint8_t *out, size_t cap, size_t *outn)
{
    HrInf z;
    static HrHuf lc, dc;
    int last;
    memset(&z, 0, sizeof z);
    z.s = src; z.n = n; z.o = out; z.oc = cap;
    do {
        int type;
        last = hr_inf_bits(&z, 1);
        type = hr_inf_bits(&z, 2);
        if (z.err) return 0;
        if (type == 0) {
            int len, nlen;
            z.bb = 0; z.bc = 0;
            if (z.p + 4 > z.n) return 0;
            len = z.s[z.p] | (z.s[z.p + 1] << 8);
            nlen = z.s[z.p + 2] | (z.s[z.p + 3] << 8);
            z.p += 4;
            if ((len ^ 0xFFFF) != nlen || z.p + (size_t)len > z.n || z.on + (size_t)len > z.oc) return 0;
            memcpy(z.o + z.on, z.s + z.p, (size_t)len);
            z.on += (size_t)len; z.p += (size_t)len;
        } else if (type == 1) {
            uint8_t l[320];
            int i;
            for (i = 0; i < 144; i++) l[i] = 8;
            for (; i < 256; i++) l[i] = 9;
            for (; i < 280; i++) l[i] = 7;
            for (; i < 288; i++) l[i] = 8;
            hr_huf_build(&lc, l, 288);
            for (i = 0; i < 30; i++) l[i] = 5;
            hr_huf_build(&dc, l, 30);
            if (!hr_inf_codes(&z, &lc, &dc)) return 0;
        } else if (type == 2) {
            static const uint8_t order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
            uint8_t l[320];
            int nlen = hr_inf_bits(&z, 5) + 257, ndist = hr_inf_bits(&z, 5) + 1, ncode = hr_inf_bits(&z, 4) + 4, i, idx;
            HrHuf cl;
            if (z.err || nlen > 286 || ndist > 30) return 0;
            memset(l, 0, sizeof l);
            for (i = 0; i < ncode; i++) l[order[i]] = (uint8_t)hr_inf_bits(&z, 3);
            if (z.err) return 0;
            hr_huf_build(&cl, l, 19);
            idx = 0;
            memset(l, 0, sizeof l);
            while (idx < nlen + ndist) {
                int sym = hr_huf_dec(&z, &cl);
                if (sym < 0 || z.err) return 0;
                if (sym < 16) l[idx++] = (uint8_t)sym;
                else {
                    int rep, prev = 0;
                    if (sym == 16) { if (idx == 0) return 0; prev = l[idx - 1]; rep = 3 + hr_inf_bits(&z, 2); }
                    else if (sym == 17) rep = 3 + hr_inf_bits(&z, 3);
                    else rep = 11 + hr_inf_bits(&z, 7);
                    if (idx + rep > nlen + ndist) return 0;
                    while (rep--) l[idx++] = (uint8_t)prev;
                }
            }
            hr_huf_build(&lc, l, nlen);
            hr_huf_build(&dc, l + nlen, ndist);
            if (!hr_inf_codes(&z, &lc, &dc)) return 0;
        } else return 0;
    } while (!last);
    *outn = z.on;
    return 1;
}

static int hr_paeth(int a, int b, int c)
{
    int p = a + b - c, pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

static uint32_t hr_be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

#define HR_PNG_MAXPIX (4u * 1024u * 1024u)
/* Decodifica un PNG (sin entrelazado). Devuelve NULL si salio bien (*pix = w*h ARGB, con malloc) o el motivo del fallo. */
static const char *hr_png_decode(const uint8_t *f, size_t fn, uint32_t **pix, int *pw, int *ph)
{
    size_t pos = 8, zn = 0, rawn = 0, rb, rawcap;
    uint8_t *z = NULL, *raw = NULL, pal[256][4];
    uint32_t w = 0, h = 0, y, x;
    int depth = 0, ct = -1, il = 0, have_hdr = 0, ch, bpp, npal = 0, i;
    uint32_t *out = NULL;
    const char *err = "PNG DANADO";
    memset(pal, 255, sizeof pal);
    *pix = NULL;
    if (fn < 33 || memcmp(f, "\x89PNG\r\n\x1a\n", 8)) return "NO ES UN PNG";
    z = (uint8_t *)malloc(fn);
    if (!z) return "SIN MEMORIA";
    while (pos + 12 <= fn) {
        uint32_t cl = hr_be32(f + pos);
        const uint8_t *tp = f + pos + 4, *cd = f + pos + 8;
        if ((size_t)cl > fn - pos - 12) { err = "PNG CORTADO"; goto fail; }
        if (!memcmp(tp, "IHDR", 4) && cl >= 13) {
            w = hr_be32(cd); h = hr_be32(cd + 4); depth = cd[8]; ct = cd[9]; il = cd[12];
            if (cd[10] != 0 || cd[11] != 0) { err = "PNG NO SOPORTADO"; goto fail; }
            have_hdr = 1;
        } else if (!memcmp(tp, "PLTE", 4)) {
            npal = (int)(cl / 3); if (npal > 256) npal = 256;
            for (i = 0; i < npal; i++) { pal[i][0] = cd[i * 3]; pal[i][1] = cd[i * 3 + 1]; pal[i][2] = cd[i * 3 + 2]; }
        } else if (!memcmp(tp, "tRNS", 4) && ct == 3) {
            for (i = 0; i < (int)cl && i < 256; i++) pal[i][3] = cd[i];
        } else if (!memcmp(tp, "IDAT", 4)) {
            memcpy(z + zn, cd, cl); zn += cl;
        } else if (!memcmp(tp, "IEND", 4)) break;
        pos += 12 + (size_t)cl;
    }
    if (!have_hdr || !zn) { err = "PNG INCOMPLETO"; goto fail; }
    if (il) { err = "PNG ENTRELAZADO NO SOPORTADO"; goto fail; }
    if (w < 1 || h < 1 || w > 8192 || h > 8192 || (uint64_t)w * h > HR_PNG_MAXPIX) { err = "IMAGEN MUY GRANDE"; goto fail; }
    switch (ct) {
    case 0: ch = 1; if (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16) { err = "PNG NO SOPORTADO"; goto fail; } break;
    case 2: ch = 3; if (depth != 8 && depth != 16) { err = "PNG NO SOPORTADO"; goto fail; } break;
    case 3: ch = 1; if (depth != 1 && depth != 2 && depth != 4 && depth != 8) { err = "PNG NO SOPORTADO"; goto fail; } break;
    case 4: ch = 2; if (depth != 8 && depth != 16) { err = "PNG NO SOPORTADO"; goto fail; } break;
    case 6: ch = 4; if (depth != 8 && depth != 16) { err = "PNG NO SOPORTADO"; goto fail; } break;
    default: err = "PNG NO SOPORTADO"; goto fail;
    }
    rb = ((size_t)w * (size_t)ch * (size_t)depth + 7) / 8;
    bpp = (ch * depth + 7) / 8;
    rawcap = (rb + 1) * (size_t)h;
    raw = (uint8_t *)malloc(rawcap);
    out = (uint32_t *)malloc((size_t)w * h * 4);
    if (!raw || !out) { err = "SIN MEMORIA"; goto fail; }
    if (!hr_inflate(z, zn, raw, rawcap, &rawn) || rawn < rawcap) { err = "PNG DANADO"; goto fail; }
    free(z); z = NULL;
    for (y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * (rb + 1), *prev = y ? raw + (size_t)(y - 1) * (rb + 1) + 1 : NULL;
        int ft = row[0];
        size_t k;
        uint8_t *d = row + 1;
        if (ft > 4) { err = "PNG DANADO"; goto fail; }
        for (k = 0; k < rb; k++) {
            int a = k >= (size_t)bpp ? d[k - (size_t)bpp] : 0, b = prev ? prev[k] : 0, c = (prev && k >= (size_t)bpp) ? prev[k - (size_t)bpp] : 0, v = d[k];
            switch (ft) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) >> 1; break;
            case 4: v += hr_paeth(a, b, c); break;
            default: break;
            }
            d[k] = (uint8_t)v;
        }
        for (x = 0; x < w; x++) {
            int r, g, bl, al = 255;
            if (ct == 0 || ct == 3) {
                int idx;
                if (depth == 8) idx = d[x];
                else if (depth == 16) idx = d[x * 2];
                else idx = (d[(x * (uint32_t)depth) >> 3] >> (8 - depth - (int)((x * (uint32_t)depth) & 7))) & ((1 << depth) - 1);
                if (ct == 3) { r = pal[idx][0]; g = pal[idx][1]; bl = pal[idx][2]; al = pal[idx][3]; }
                else { if (depth < 8) idx = idx * 255 / ((1 << depth) - 1); r = g = bl = idx; }
            } else if (ct == 2) {
                int st = depth == 16 ? 2 : 1;
                r = d[x * 3 * st]; g = d[x * 3 * st + st]; bl = d[x * 3 * st + 2 * st];
            } else if (ct == 4) {
                int st = depth == 16 ? 2 : 1;
                r = g = bl = d[x * 2 * st]; al = d[x * 2 * st + st];
            } else {
                int st = depth == 16 ? 2 : 1;
                r = d[x * 4 * st]; g = d[x * 4 * st + st]; bl = d[x * 4 * st + 2 * st]; al = d[x * 4 * st + 3 * st];
            }
            if (al != 255) { r = (r * al + 8 * (255 - al)) / 255; g = (g * al + 12 * (255 - al)) / 255; bl = (bl * al + 40 * (255 - al)) / 255; }
            out[(size_t)y * w + x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
        }
    }
    free(raw);
    *pix = out; *pw = (int)w; *ph = (int)h;
    return NULL;
fail:
    free(z); free(raw); free(out);
    return err;
}

/* ---- caratulas: USRDIR/covers/<nombre de la ROM sin extension>.png ---- */
#define HR_COVMAX 600
#define HR_COV_W 312
#define HR_COV_H 280
static char g_cov_names[HR_COVMAX][100];
static int  g_cov_n;
static uint32_t g_cov_pix[HR_COV_W * HR_COV_H];
static int  g_cov_w, g_cov_h, g_cov_state;           /* state: 0 = esperando, 1 = lista, 2 = no hay archivo, 3 = error */
static const char *g_cov_err = "";

static int hr_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == *b;
}

static void hr_cov_scan(void)
{
    char path[320];
    DIR *d;
    struct dirent *e;
    g_cov_n = 0;
    snprintf(path, sizeof path, "%s/covers", g_dir);
    d = opendir(path);
    if (!d) {
        mkdir(path, 0777);                   /* la crea para que se sepa donde van las caratulas (como en NesNet) */
        d = opendir(path);
        if (!d) { logf_("covers: no existe %s y no pude crearla", path); return; }
        logf_("covers: carpeta creada: %s", path);
    }
    while ((e = readdir(d)) != NULL && g_cov_n < HR_COVMAX) {
        size_t n = strlen(e->d_name);
        if (n > 4 && n < sizeof g_cov_names[0] && hr_ieq(e->d_name + n - 4, ".png")) { memcpy(g_cov_names[g_cov_n], e->d_name, n + 1); g_cov_n++; }
    }
    closedir(d);
    logf_("covers: %d archivos .png en %s", g_cov_n, path);
}

/* nombre de la ROM sin la extension (lo que se busca en covers/) */
static void hr_rom_base(const char *name, char *out, size_t cap)
{
    const char *dot = strrchr(name, '.');
    size_t n = dot && dot > name ? (size_t)(dot - name) : strlen(name);
    if (n >= cap) n = cap - 1;
    memcpy(out, name, n);
    out[n] = 0;
}

static void hr_cov_fit(const uint32_t *src, int sw, int sh)
{
    int dw, dh, dx, dy;
    if ((uint64_t)sw * HR_COV_H > (uint64_t)sh * HR_COV_W) { dw = HR_COV_W; dh = (int)((int64_t)sh * HR_COV_W / sw); }
    else { dh = HR_COV_H; dw = (int)((int64_t)sw * HR_COV_H / sh); }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > HR_COV_W) dw = HR_COV_W;
    if (dh > HR_COV_H) dh = HR_COV_H;
    for (dy = 0; dy < dh; dy++) {
        int y0 = (int)((int64_t)dy * sh / dh), y1 = (int)((int64_t)(dy + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        for (dx = 0; dx < dw; dx++) {
            int x0 = (int)((int64_t)dx * sw / dw), x1 = (int)((int64_t)(dx + 1) * sw / dw), xx, yy;
            uint32_t r = 0, g = 0, b = 0, cnt;
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            for (yy = y0; yy < y1; yy++)
                for (xx = x0; xx < x1; xx++) {
                    uint32_t p = src[(size_t)yy * sw + xx];
                    r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255;
                }
            cnt = (uint32_t)((y1 - y0) * (x1 - x0));
            g_cov_pix[dy * HR_COV_W + dx] = 0xFF000000u | ((r / cnt) << 16) | ((g / cnt) << 8) | (b / cnt);
        }
    }
    g_cov_w = dw; g_cov_h = dh;
}

static void hr_cov_load(const char *romname)
{
    char base[ROM_NAMELEN], path[460];
    int i, found = -1;
    uint8_t *buf = NULL;
    size_t bs = 0;
    uint32_t *pix = NULL;
    int pw = 0, ph = 0;
    const char *er;
    hr_rom_base(romname, base, sizeof base);
    for (i = 0; i < g_cov_n && found < 0; i++) {
        size_t bl = strlen(base);
        if (strlen(g_cov_names[i]) == bl + 4 && hr_ieq(g_cov_names[i] + bl, ".png")) {
            char t[100];
            memcpy(t, g_cov_names[i], bl); t[bl] = 0;
            if (hr_ieq(t, base)) found = i;
        }
    }
    if (found < 0) { g_cov_state = 2; return; }
    snprintf(path, sizeof path, "%s/covers/%s", g_dir, g_cov_names[found]);
    if (!read_whole_file(path, &buf, &bs)) { g_cov_state = 3; g_cov_err = "NO PUDE LEER LA IMAGEN"; return; }
    if (bs > 16u * 1024u * 1024u) { free(buf); g_cov_state = 3; g_cov_err = "IMAGEN MUY GRANDE"; return; }
    er = hr_png_decode(buf, bs, &pix, &pw, &ph);
    free(buf);
    if (er) { g_cov_state = 3; g_cov_err = er; logf_("covers: %s: %s", path, er); return; }
    hr_cov_fit(pix, pw, ph);
    free(pix);
    g_cov_state = 1;
}

/* ---- pantallas ---- */
static void hr_bar(const char *text)
{
    int x0 = 117, by = 566, y;
    for (y = 0; y < 52; y++) {
        int xl = x0 + 20 - y * 20 / 52, xr = HR_W - x0 - y * 20 / 52;
        hr_rect(xl, by + y, xr - xl, 1, HC_CARD);
    }
    hr_line(x0 + 20, by, HR_W - x0, by, 2, HC_LINE);
    hr_line(x0, by + 52, HR_W - x0 - 20, by + 52, 2, HC_LINE);
    hr_line(x0 + 20, by, x0, by + 52, 2, HC_LINE);
    hr_line(HR_W - x0, by, HR_W - x0 - 20, by + 52, 2, HC_LINE);
    hr_text(HF_MS17, 640, by + 26, text, HC_TXT, "cm", 0);
}

static void hr_show_draw(const char *l1, const char *l2, const char *l3)
{
    char t[100];
    hr_begin();
    hr_logo(110);
    hr_card(340, 250, 600, 220, 24, 0);
    if (l1) { hr_fit(HF_OB19, l1, 540, t, sizeof t); hr_text(HF_OB19, 640, 322, t, HC_CY, "cm", 0); }
    if (l2) { hr_fit(HF_MS17, l2, 540, t, sizeof t); hr_text(HF_MS17, 640, 380, t, HC_TXT, "cm", 0); }
    if (l3) { hr_fit(HF_MS15, l3, 540, t, sizeof t); hr_text(HF_MS15, 640, 424, t, HC_DIM, "cm", 0); }
    hr_text(HF_OM14, 1160, 676, "V0.2", HC_DIM, "rm", 0);
}

static void hr_menu_draw(int sel, int has_rom, const char *rom_name)
{
    static const char *const names[6] = { "ELEGIR ROM", "CREAR SALA", "UNIRSE A SALA", "SOLO / 2 JUGADORES", "MULTIJUGADOR 2 VS 2", "OPCIONES" };
    static const char *const descs[6] = { "Busca un juego en tu carpeta de ROMs", "Crea una sala 1 vs 1 y comparte el código", "Entra a la sala de tu amigo con su código",
                                           "Juega en esta PS3, hasta 2 mandos", "Dos jugadores por PS3 en línea", "Pantalla, volumen e información de red" };
    static const int icons[6] = { HI_CART, HI_PLUS, HI_LINK, HI_PAD, HI_FOUR, HI_GEAR };
    int i, cw = 330, ch = 170, gp = 28, x0 = (HR_W - 3 * 330 - 2 * 28) / 2, y0 = 176;
    char t[100];
    hr_begin();
    hr_logo(38);
    hr_text(HF_MS14, 640, 108, "MEGA DRIVE, MASTER SYSTEM Y GAME GEAR CON NETPLAY", HC_DIM, "ct", 4);
    if (has_rom) {
        char nm[ROM_NAMELEN], fit[110];
        hr_rom_base(rom_name, nm, sizeof nm);
        snprintf(t, sizeof t, "ROM:  %s", nm);
        hr_fit(HF_MS15, t, 700, fit, sizeof fit);
        hr_text(HF_MS15, 640, 142, fit, HC_CY, "cm", 0);
    } else hr_text(HF_MS15, 640, 142, "ROM: ninguna (elige una)", HC_WARN, "cm", 0);
    for (i = 0; i < 6; i++) {
        int c = i % 3, r = i / 3, x = x0 + c * (cw + gp), y = y0 + r * (ch + gp);
        int locked = !has_rom && i != 0 && i != 5, s = i == sel;
        uint32_t ic = locked ? (s ? HC_LOCKS : HC_LOCK) : (s ? HC_CY : HC_DIM), tc = locked ? (s ? HC_LOCKS : HC_LOCK) : (s ? HC_WHITE : HC_SIL);
        hr_card(x, y, cw, ch, 24, s);
        hr_icon(icons[i], x + cw / 2, y + 68, ic);
        hr_text(s ? HF_OB17 : HF_OB15, x + cw / 2, y + 134, names[i], tc, "cm", 0);
    }
    hr_bar(!has_rom && sel != 0 && sel != 5 ? "Primero elige una ROM (ELEGIR ROM)" : descs[sel]);
    {
        HrBtn bt[2] = { { 0, "ACEPTAR" }, { 1, "SALIR AL XMB" } };
        hr_btns(bt, 2, NULL);
    }
}

static void hr_menu4_draw(int sel)
{
    static const char *const names[2] = { "CREAR SALA 2 VS 2", "UNIRSE A SALA 2 VS 2" };
    int i;
    hr_begin();
    hr_head("MULTIJUGADOR 2 VS 2", "Dos jugadores por PS3, en línea");
    for (i = 0; i < 2; i++) {
        int x = 230 + i * 440, y = 240, s = i == sel;
        hr_card(x, y, 380, 190, 26, s);
        hr_icon(i == 0 ? HI_PLUS : HI_LINK, x + 190, y + 76, s ? HC_CY : HC_DIM);
        hr_text(s ? HF_OB17 : HF_OB15, x + 190, y + 152, names[i], s ? HC_WHITE : HC_SIL, "cm", 0);
    }
    hr_bar("El host usa los mandos 1 y 2; quien se une, el 3 y el 4");
    {
        HrBtn bt[2] = { { 0, "ACEPTAR" }, { 1, "VOLVER" } };
        hr_btns(bt, 2, NULL);
    }
}

static void hr_opt_draw(int sel)
{
    static const char *const labels[5] = { "PANTALLA", "VOLUMEN", "INFO DE RED EN PARTIDA", "CAPTURAS", "VOLVER" };
    static const char *const nets[3] = { "Solo al inicio (5 s)", "Siempre", "No mostrar" };
    static const char *const scr_desc[3] = { "Original: píxeles cuadrados, como siempre.", "4:3 real: la proporción de las TV de antes.", "16:9 estirada a pantalla ancha." };
    static const char *const net_desc[3] = { "Delay, FPS y trabas se ven los primeros 5 segundos.", "Delay, FPS y trabas en vivo, arriba a la izquierda.", "Solo sale el aviso rojo de desincronización." };
    int i, x0 = 120, y0 = 160, w = 760, h = 62, g = 10;
    char val[40], t[160];
    char lines[6][64];
    int nl;
    hr_begin();
    hr_head("OPCIONES", "Se guardan solas");
    for (i = 0; i < 5; i++) {
        int y = y0 + i * (h + g), s = i == sel;
        hr_card(x0, y, w, h, 14, s);
        hr_text(s ? HF_OB19 : HF_OM18, x0 + 34, y + h / 2, labels[i], s ? HC_WHITE : HC_SIL, "lm", 0);
        if (i == 0) hr_text(HF_MS17B, x0 + w - 30, y + h / 2, screen_names[g_screen], s ? HC_CY : HC_TXT, "rm", 0);
        else if (i == 1) {
            int bx = x0 + w - 30 - 240;
            snprintf(val, sizeof val, "%d %%", g_volume);
            hr_rr_fill(bx, y + h / 2 - 5, bx + 170, y + h / 2 + 5, 5, 0xFF1E285Au);
            if (g_volume > 0) hr_rr_fill(bx, y + h / 2 - 5, bx + 170 * g_volume / 100, y + h / 2 + 5, 5, HC_CY);
            hr_text(HF_MS17B, x0 + w - 30, y + h / 2, val, s ? HC_CY : HC_TXT, "rm", 0);
        } else if (i == 2) hr_text(HF_MS17B, x0 + w - 30, y + h / 2, nets[g_netinfo], s ? HC_CY : HC_TXT, "rm", 0);
        else if (i == 3) hr_text(HF_MS17B, x0 + w - 30, y + h / 2, "VER / BORRAR / USB", s ? HC_CY : HC_TXT, "rm", 0);
    }
    hr_card(920, 160, 240, 5 * (h + g) - g, 22, 0);
    hr_text(HF_OB17, 1040, 196, "CONSEJO", HC_CY, "cm", 0);
    if (sel == 0) snprintf(t, sizeof t, "%s", scr_desc[g_screen]);
    else if (sel == 1) snprintf(t, sizeof t, "%s", g_volume == 0 ? "Silencio." : "100 % es el volumen de siempre. En el menú no suena nada: se oye al jugar.");
    else if (sel == 2) snprintf(t, sizeof t, "%s", net_desc[g_netinfo]);
    else if (sel == 3) snprintf(t, sizeof t, "Las capturas se toman con L2 en partida. Aquí las ves, las borras o las copias a un USB.");
    else snprintf(t, sizeof t, "Vuelve al menú principal.");
    nl = hr_wrap(HF_MS15, t, 200, lines, 6);
    for (i = 0; i < nl; i++) hr_text(HF_MS15, 1040, 240 + i * 26, lines[i], HC_TXT, "cm", 0);
    if (sel < 3) { hr_text(HF_OM14, 1040, 384, "IZQ / DER", HC_DIM, "cm", 0); hr_text(HF_MS14, 1040, 408, "cambia el valor", HC_DIM, "cm", 0); }
    else if (sel == 3) { hr_text(HF_OM14, 1040, 420, "X", HC_DIM, "cm", 0); hr_text(HF_MS14, 1040, 444, "abre el visor", HC_DIM, "cm", 0); }
    {
        HrBtn bt[2] = { { 0, "ELEGIR" }, { 1, "VOLVER" } };
        hr_btns(bt, 2, NULL);
    }
}

static void hr_rom_draw(int sel, int top, int vis)
{
    int i, x0 = 120, y0 = 156, w = 620, h = 50, g = 6, fx = 780, fy = 156, fw = 380, fh = 8 * 56 - 6, ax = fx + 34, ay = fy + 40, cy;
    char sub[64], t[200], fit[200], base[ROM_NAMELEN];
    hr_begin();
    snprintf(sub, sizeof sub, "USRDIR/roms  -  %d ROM%s", g_nroms, g_nroms == 1 ? "" : "s");
    hr_head("ELEGIR ROM", sub);
    if (g_nroms == 0) {
        HrBtn bt[1] = { { 1, "VOLVER" } };
        hr_card(260, 190, 760, 280, 28, 0);
        hr_text(HF_OB19, 640, 268, "NO HAY ROMS EN LA CARPETA", HC_WHITE, "cm", 0);
        hr_text(HF_OB17, 640, 322, "MEGA00001/USRDIR/roms", HC_CY, "cm", 0);
        hr_text(HF_MS17, 640, 380, "Pon ahí tus ROMs (.md .bin .gen .sms .gg o .zip) y vuelve a entrar.", HC_TXT, "cm", 0);
        hr_btns(bt, 1, NULL);
        return;
    }
    for (i = 0; i < vis && top + i < g_nroms; i++) {
        int k = top + i, y = y0 + i * (h + g), s = k == sel;
        hr_card(x0, y, w, h, 12, s);
        hr_rom_base(g_roms[k].name, base, sizeof base);
        hr_fit(s ? HF_OB17 : HF_OM16, base, w - 60, fit, sizeof fit);
        hr_text(s ? HF_OB17 : HF_OM16, x0 + 30, y + h / 2, fit, s ? HC_WHITE : HC_SIL, "lm", 0);
    }
    if (top > 0) hr_tri(760, y0 + 14, 12, 0, HC_CY);
    if (top + vis < g_nroms) hr_tri(760, y0 + vis * (h + g) - g - 14, 12, 1, HC_CY);
    hr_card(fx, fy, fw, fh, 22, 0);
    hr_rom_base(g_roms[sel].name, base, sizeof base);
    if (g_cov_state == 1) {
        int px = ax + (HR_COV_W - g_cov_w) / 2, py = ay + (HR_COV_H - g_cov_h) / 2, yy, xx;
        hr_rect_a(px + 4, py + 8, g_cov_w, g_cov_h, 0xFF000000u, 120);
        for (yy = 0; yy < g_cov_h; yy++)
            for (xx = 0; xx < g_cov_w; xx++) g_hr[(py + yy) * HR_W + px + xx] = g_cov_pix[yy * HR_COV_W + xx];
    } else if (g_cov_state == 2) {
        hr_text(HF_OM16, ax + HR_COV_W / 2, ay + HR_COV_H / 2 - 12, "SIN CARÁTULA", HC_DIM, "cm", 0);
        hr_text(HF_MS13, ax + HR_COV_W / 2, ay + HR_COV_H / 2 + 16, "Pon un PNG con el nombre de abajo", HC_DIM, "cm", 0);
    } else if (g_cov_state == 3) {
        hr_text(HF_OM14, ax + HR_COV_W / 2, ay + HR_COV_H / 2 - 8, "NO PUDE MOSTRARLA", HC_WARN, "cm", 0);
        hr_fit(HF_MS13, g_cov_err, 300, fit, sizeof fit);
        hr_text(HF_MS13, ax + HR_COV_W / 2, ay + HR_COV_H / 2 + 16, fit, HC_DIM, "cm", 0);
    }
    cy = ay + HR_COV_H + 34;
    hr_fit(HF_OB17, base, fw - 40, fit, sizeof fit);
    hr_text(HF_OB17, fx + fw / 2, cy, fit, HC_WHITE, "cm", 0);
    if (g_roms[sel].has_crc) snprintf(t, sizeof t, "%u KB  -  CRC %08X", (unsigned)((g_roms[sel].size + 512) / 1024), (unsigned)g_roms[sel].crc);
    else snprintf(t, sizeof t, "%u KB  -  CRC ........", (unsigned)((g_roms[sel].size + 512) / 1024));
    hr_text(HF_MS14, fx + fw / 2, cy + 28, t, HC_DIM, "cm", 0);
    snprintf(t, sizeof t, "%d / %d", sel + 1, g_nroms);
    hr_text(HF_OM14, fx + fw / 2, cy + 52, t, HC_CY, "cm", 0);
    snprintf(t, sizeof t, "covers/%s.png", base);
    hr_fit(HF_MS13, t, fw - 40, fit, sizeof fit);
    hr_text(HF_MS13, fx + fw / 2, cy + 78, fit, HC_DIM, "cm", 0);
    {
        HrBtn bt[2] = { { 0, "JUGAR" }, { 1, "VOLVER" } };
        hr_btns(bt, 2, "IZQ / DER: saltar 10");
    }
}

static void hr_code_draw(const int *d, int pos, int saved)
{
    int i, x = 0, pitch = 56, total = 10 * pitch + 2 * 24, sx;
    char t[40];
    hr_begin();
    hr_head("UNIRSE A SALA", "Escribe el código del host");
    hr_card(190, 170, 900, 330, 28, 0);
    hr_text(HF_OM16, 640, 214, "CÓDIGO DE SALA", HC_DIM, "cm", 0);
    sx = 640 - total / 2;
    for (i = 0; i < 10; i++) {
        char c[2];
        int cx;
        c[0] = (char)('0' + d[i]); c[1] = 0;
        x = sx + i * pitch + (i >= 3 ? 24 : 0) + (i >= 6 ? 24 : 0);
        cx = x + pitch / 2 - 4;
        if (i == pos) {
            hr_rr_fill(x, 252, x + pitch - 8, 338, 8, HC_SEL);
            hr_tri(cx, 262, 10, 0, HC_CY);
            hr_tri(cx, 328, 10, 1, HC_CY);
        }
        hr_text(HF_CODE, cx, 296, c, i == pos ? HC_CY : HC_WHITE, "cm", 0);
        if (i == pos) hr_line(x + 4, 344, x + pitch - 12, 344, 3, HC_CY);
    }
    snprintf(t, sizeof t, "Dígito %d de 10", pos + 1);
    hr_text(HF_MS17, 640, 392, t, HC_TXT, "cm", 0);
    if (saved) hr_text(HF_MS15, 640, 432, "Último código usado (START: conectar)", 0xFF80FF80u, "cm", 0);
    else hr_text(HF_MS15, 640, 432, "ARRIBA / ABAJO cambia el dígito  -  IZQ / DER te mueve", HC_DIM, "cm", 0);
    {
        HrBtn bt[2] = { { 2, "CONECTAR" }, { 1, "CANCELAR" } };
        hr_btns(bt, 2, NULL);
    }
}

static void hr_host_draw(const char *code, const char *l2, const char *l3, uint32_t col3, int one)
{
    int i;
    char pc[24], t[80];
    const char *lab[4] = { "JUEGO", "RED", "PUERTO", "ESTADO" };
    char val[4][96];
    uint32_t vc[4];
    hr_begin();
    hr_head(one ? "SALA 1 VS 1" : "SALA 2 VS 2", one ? "Eres el anfitrión - mando 1" : "Eres el anfitrión - mandos 1 y 2");
    hr_card(260, 160, 760, 420, 28, 0);
    hr_text(HF_OM16, 640, 204, "CÓDIGO DE SALA", HC_DIM, "cm", 0);
    code_pretty(code, pc);
    hr_text(HF_CODE, 640, 270, pc, HC_CY, "cm", 0);
    hr_line(330, 326, 950, 326, 1, HC_LINE);
    if (g_rom) { hr_rom_base(g_rom_name, t, sizeof t); snprintf(val[0], sizeof val[0], "%s", t); } else snprintf(val[0], sizeof val[0], "-");
    snprintf(val[1], sizeof val[1], "%s", l3);
    snprintf(val[2], sizeof val[2], "%s", strncmp(l2, "PUERTO TCP ", 11) == 0 ? l2 + 11 : l2);
    if (one) snprintf(val[3], sizeof val[3], "Esperando a tu amigo...");
    else snprintf(val[3], sizeof val[3], "Esperando - adaptador: %s", adapter_names[g_adapter]);
    vc[0] = HC_WHITE; vc[1] = col3; vc[2] = HC_TXT; vc[3] = HC_TXT;
    for (i = 0; i < 4; i++) {
        char fit[100];
        int yy = 366 + i * 42;
        hr_text(HF_OM14, 330, yy, lab[i], HC_DIM, "lm", 0);
        hr_fit(HF_MS18, val[i], 440, fit, sizeof fit);
        hr_text(HF_MS18, 950, yy, fit, vc[i], "rm", 0);
    }
    hr_text(HF_MS15, 640, 548, one ? "Pasa este código a tu amigo para que pulse UNIRSE A SALA." : "Pasa el código a tu amigo.  TRIÁNGULO: cambia el adaptador de 4 mandos.", HC_DIM, "cm", 0);
    {
        HrBtn bt[1] = { { 1, "CERRAR SALA" } };
        hr_btns(bt, 1, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* v0.3.5: visor de capturas (OPCIONES > CAPTURAS): lista + vista previa, ver en grande, borrar y copiar al USB          */
/* ------------------------------------------------------------------ */
#define SH_MAX   1000
#define SH_PW    432                          /* vista previa 16:9 */
#define SH_PH    243
static char     g_sh_names[SH_MAX][64];
static int      g_sh_n;
static uint32_t g_sh_pix[SH_PW * SH_PH];
static int      g_sh_pw, g_sh_ph, g_sh_iw, g_sh_ih, g_sh_state;   /* estado: 0 sin cargar, 1 lista, 3 fallo */
static long     g_sh_kb;
static const char *g_sh_err = "";

static char     g_sh_mark[SH_MAX];            /* v0.3.7: 1 = captura marcada (R1) */
static int sh_nmarks(void) { int i, n = 0; for (i = 0; i < g_sh_n; i++) if (g_sh_mark[i]) n++; return n; }
static int sh_cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void shots_scan(void)
{
    char path[320];
    DIR *d;
    struct dirent *e;
    g_sh_n = 0;
    memset(g_sh_mark, 0, sizeof g_sh_mark);
    snprintf(path, sizeof path, "%s/screenshots", g_dir);
    d = opendir(path);
    if (!d) return;
    while ((e = readdir(d)) != NULL && g_sh_n < SH_MAX) {
        size_t n = strlen(e->d_name);
        if (n > 4 && n < sizeof g_sh_names[0] && hr_ieq(e->d_name + n - 4, ".png")) { memcpy(g_sh_names[g_sh_n], e->d_name, n + 1); g_sh_n++; }
    }
    closedir(d);
    qsort(g_sh_names, (size_t)g_sh_n, sizeof g_sh_names[0], sh_cmp);
    logf_("capturas: %d archivos .png en %s", g_sh_n, path);
}

/* escala src (sw x sh) para que quepa en mw x mh sin deformar (promedio de cada bloque); escribe en dst con ancho de fila 'pitch' */
static void sh_box_fit(const uint32_t *src, int sw, int sh, int mw, int mh, uint32_t *dst, int pitch, int *ow, int *oh)
{
    int dw, dh, dx, dy;
    if (sw <= mw && sh <= mh) { dw = sw; dh = sh; }
    else if ((int64_t)sw * mh > (int64_t)sh * mw) { dw = mw; dh = (int)((int64_t)sh * mw / sw); }
    else { dh = mh; dw = (int)((int64_t)sw * mh / sh); }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    for (dy = 0; dy < dh; dy++) {
        int y0 = (int)((int64_t)dy * sh / dh), y1 = (int)((int64_t)(dy + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        for (dx = 0; dx < dw; dx++) {
            int x0 = (int)((int64_t)dx * sw / dw), x1 = (int)((int64_t)(dx + 1) * sw / dw), xx, yy;
            uint32_t r = 0, g = 0, b = 0, cnt;
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            for (yy = y0; yy < y1; yy++)
                for (xx = x0; xx < x1; xx++) {
                    uint32_t p = src[(size_t)yy * sw + xx];
                    r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255;
                }
            cnt = (uint32_t)((y1 - y0) * (x1 - x0));
            dst[(size_t)dy * pitch + dx] = 0xFF000000u | ((r / cnt) << 16) | ((g / cnt) << 8) | (b / cnt);
        }
    }
    *ow = dw; *oh = dh;
}

/* lee y decodifica la captura i (NULL = bien; *pix con malloc) */
static const char *shots_decode(int i, uint32_t **pix, int *w, int *h, long *kb)
{
    char path[420];
    uint8_t *buf = NULL;
    size_t bs = 0;
    const char *er;
    snprintf(path, sizeof path, "%s/screenshots/%s", g_dir, g_sh_names[i]);
    if (!read_whole_file(path, &buf, &bs)) return "NO PUDE LEER LA IMAGEN";
    if (kb) *kb = (long)((bs + 1023) / 1024);
    if (bs > 16u * 1024u * 1024u) { free(buf); return "IMAGEN MUY GRANDE"; }
    er = hr_png_decode(buf, bs, pix, w, h);
    free(buf);
    if (er) logf_("capturas: %s: %s", path, er);
    return er;
}

static void shots_preview(int i)
{
    uint32_t *pix = NULL;
    int w = 0, h = 0;
    g_sh_kb = 0;
    g_sh_err = shots_decode(i, &pix, &w, &h, &g_sh_kb);
    if (g_sh_err) { g_sh_state = 3; return; }
    sh_box_fit(pix, w, h, SH_PW, SH_PH, g_sh_pix, SH_PW, &g_sh_pw, &g_sh_ph);
    g_sh_iw = w; g_sh_ih = h;
    free(pix);
    g_sh_state = 1;
}

/* primer USB conectado (/dev_usb000 a /dev_usb007). En PC (pruebas) la carpeta NESNET_USBROOT. */
static int usb_find(char *out, size_t cap)
{
#ifdef NESNET_HOST
    const char *e = getenv("NESNET_USBROOT");
    DIR *d;
    if (!e) return 0;
    d = opendir(e);
    if (!d) return 0;
    closedir(d);
    snprintf(out, cap, "%s", e);
    return 1;
#else
    int k;
    for (k = 0; k < 8; k++) {
        char p[32];
        DIR *d;
        snprintf(p, sizeof p, "/dev_usb%03d", k);
        d = opendir(p);
        if (d) { closedir(d); snprintf(out, cap, "%s", p); return 1; }
    }
    return 0;
#endif
}

static int copy_file(const char *src, const char *dst)
{
    static uint8_t b[65536];
    FILE *fi = fopen(src, "rb"), *fo;
    size_t n;
    int ok = 1;
    if (!fi) return 0;
    fo = fopen(dst, "wb");
    if (!fo) { fclose(fi); return 0; }
    while ((n = fread(b, 1, sizeof b, fi)) > 0) if (fwrite(b, 1, n, fo) != n) { ok = 0; break; }
    if (ferror(fi)) ok = 0;
    fclose(fi);
    if (fclose(fo) != 0) ok = 0;
    if (!ok) remove(dst);
    return ok;
}

/* copia las capturas MARCADAS (o todas, si no hay ninguna marcada) a <USB>/MegaGenesis/screenshots. Escribe el resultado en l1/l2. */
static void shots_to_usb(char *l1, char *l2, size_t cap)
{
    char usb[300], dir[360], src[420], dst[460], t[64];
    int i, k = 0, total, ok = 0, bad = 0, only = sh_nmarks() > 0;
    total = only ? sh_nmarks() : g_sh_n;
    if (g_sh_n == 0) { snprintf(l1, cap, "NO HAY CAPTURAS PARA COPIAR"); l2[0] = 0; return; }
    if (!usb_find(usb, sizeof usb)) { snprintf(l1, cap, "NO ENCONTRÉ NINGÚN USB"); snprintf(l2, cap, "Conecta un USB (FAT32) y reintenta."); return; }
    snprintf(dir, sizeof dir, "%s/MegaGenesis", usb);
    mkdir(dir, 0777);
    snprintf(dir, sizeof dir, "%s/MegaGenesis/screenshots", usb);
    mkdir(dir, 0777);
    logf_("capturas: copiando %d (%s) al USB %s", total, only ? "marcadas" : "todas", dir);
    for (i = 0; i < g_sh_n && g_running; i++) {
        if (only && !g_sh_mark[i]) continue;
        pump();
        k++;
        snprintf(t, sizeof t, "%d / %d", k, total);
        ui_show("COPIANDO AL USB...", t, g_sh_names[i]);
        snprintf(src, sizeof src, "%s/screenshots/%s", g_dir, g_sh_names[i]);
        snprintf(dst, sizeof dst, "%s/%s", dir, g_sh_names[i]);
        if (copy_file(src, dst)) ok++; else { bad++; logf_("AVISO: capturas: no pude copiar %s a %s (errno=%d)", src, dst, errno); }
    }
    logf_("capturas: USB: %d copiadas, %d fallaron", ok, bad);
    if (bad == 0) snprintf(l1, cap, "%d CAPTURA%s COPIADA%s AL USB", ok, ok == 1 ? "" : "S", ok == 1 ? "" : "S");
    else snprintf(l1, cap, "COPIADAS %d, FALLARON %d", ok, bad);
    snprintf(l2, cap, "%s/MegaGenesis/screenshots", usb + (usb[0] == '/' ? 1 : 0));
}

static int g_sh_nobtn;                        /* 1 = hay una ventana encima: sus botones reemplazan a los de abajo */
static void hr_shots_btns(int full)
{
    if (g_sh_nobtn) return;
    if (full) {
        HrBtn bt[4] = { { 5, "MARCAR" }, { 3, "BORRAR" }, { 4, "COPIAR USB" }, { 1, "VOLVER" } };
        hr_btns(bt, 4, "IZQ / DER: otra");
    } else {
        HrBtn bt[5] = { { 0, "VER" }, { 5, "MARCAR" }, { 3, "BORRAR" }, { 4, "COPIAR USB" }, { 1, "VOLVER" } };
        hr_btns(bt, 5, NULL);
    }
}

/* ventana encima de lo que ya hay en g_hr: confirmar borrado (kind 1) o mensaje (kind 2) */
static int g_sh_deln;                         /* v0.3.7: cuantas capturas se van a borrar */
static void hr_shots_popup(int kind, const char *a, const char *b)
{
    char fit[120], q[80];
    hr_rect_a(0, 0, HR_W, HR_H, 0xFF000000u, 120);
    hr_card(340, 220, 600, 240, 26, 0);
    if (kind == 1) {
        if (g_sh_deln > 1) snprintf(q, sizeof q, "¿Borrar las %d capturas marcadas?", g_sh_deln);
        else snprintf(q, sizeof q, "¿Borrar esta captura?");
        hr_text(HF_OB19, 640, 286, q, HC_WHITE, "cm", 0);
        if (g_sh_deln > 1) snprintf(fit, sizeof fit, "%d capturas", g_sh_deln); else hr_fit(HF_MS17, a, 540, fit, sizeof fit);
        hr_text(HF_MS17, 640, 340, fit, HC_CY, "cm", 0);
        hr_text(HF_MS15, 640, 384, "No se puede deshacer", HC_WARN, "cm", 0);
        { HrBtn bt[2] = { { 0, "SÍ, BORRAR" }, { 1, "NO" } }; hr_btns(bt, 2, NULL); }
    } else {
        hr_fit(HF_OB19, a, 560, fit, sizeof fit);
        hr_text(HF_OB19, 640, 300, fit, HC_WHITE, "cm", 0);
        if (b && b[0]) { hr_fit(HF_MS15, b, 560, fit, sizeof fit); hr_text(HF_MS15, 640, 356, fit, HC_CY, "cm", 0); }
        { HrBtn bt[1] = { { 0, "ACEPTAR" } }; hr_btns(bt, 1, NULL); }
    }
}

static void hr_shots_draw(int sel, int top, int vis)
{
    int i, x0 = 120, y0 = 156, w = 500, h = 50, g = 6, fx = 660, fy = 156, fw = 500, fh = 8 * 56 - 6, ax = fx + 34, ay = fy + 30;
    char sub[96], t[160], fit[160];
    hr_begin();
    snprintf(sub, sizeof sub, "USRDIR/screenshots  -  %d captura%s  -  se toman con L2 en partida", g_sh_n, g_sh_n == 1 ? "" : "s");
    hr_head("CAPTURAS", sub);
    if (g_sh_n == 0) {
        HrBtn bt[1] = { { 1, "VOLVER" } };
        hr_card(260, 190, 760, 280, 28, 0);
        hr_text(HF_OB19, 640, 268, "TODAVÍA NO HAY CAPTURAS", HC_WHITE, "cm", 0);
        hr_text(HF_OB17, 640, 322, "L2 EN PARTIDA", HC_CY, "cm", 0);
        hr_text(HF_MS17, 640, 380, "Aprieta L2 en el mando 1 mientras juegas para tomar una.", HC_TXT, "cm", 0);
        hr_btns(bt, 1, NULL);
        return;
    }
    for (i = 0; i < vis && top + i < g_sh_n; i++) {
        int k = top + i, y = y0 + i * (h + g), s = k == sel;
        char nm[64];
        hr_card(x0, y, w, h, 12, s);
        hr_rom_base(g_sh_names[k], nm, sizeof nm);
        hr_fit(s ? HF_OB17 : HF_OM16, nm, w - 100, fit, sizeof fit);
        hr_text(s ? HF_OB17 : HF_OM16, x0 + 30, y + h / 2, fit, s ? HC_WHITE : HC_SIL, "lm", 0);
        if (g_sh_mark[k]) {                                                              /* v0.3.7: visto de marcada */
            int cx = x0 + w - 40, cy = y + h / 2;
            hr_line(cx - 9, cy, cx - 3, cy + 8, 4, HC_CY); hr_line(cx - 3, cy + 8, cx + 10, cy - 8, 4, HC_CY);
        }
    }
    if (top > 0) hr_tri(640, y0 + 14, 12, 0, HC_CY);
    if (top + vis < g_sh_n) hr_tri(640, y0 + vis * (h + g) - g - 14, 12, 1, HC_CY);
    hr_card(fx, fy, fw, fh, 22, 0);
    hr_rect(ax, ay, SH_PW, SH_PH, 0xFF000000u);
    if (g_sh_state == 1) {
        int px = ax + (SH_PW - g_sh_pw) / 2, py = ay + (SH_PH - g_sh_ph) / 2, yy;
        for (yy = 0; yy < g_sh_ph; yy++) memcpy(&g_hr[(py + yy) * HR_W + px], &g_sh_pix[yy * SH_PW], (size_t)g_sh_pw * 4);
    } else if (g_sh_state == 3) {
        hr_text(HF_OM14, ax + SH_PW / 2, ay + SH_PH / 2 - 8, "NO PUDE MOSTRARLA", HC_WARN, "cm", 0);
        hr_fit(HF_MS13, g_sh_err, SH_PW - 30, fit, sizeof fit);
        hr_text(HF_MS13, ax + SH_PW / 2, ay + SH_PH / 2 + 16, fit, HC_DIM, "cm", 0);
    } else hr_text(HF_MS14, ax + SH_PW / 2, ay + SH_PH / 2, "...", HC_DIM, "cm", 0);
    hr_fit(HF_OB17, g_sh_names[sel], fw - 40, fit, sizeof fit);
    hr_text(HF_OB17, fx + fw / 2, ay + SH_PH + 40, fit, HC_WHITE, "cm", 0);
    if (g_sh_state == 1) {
        snprintf(t, sizeof t, "%d x %d  -  %ld KB", g_sh_iw, g_sh_ih, g_sh_kb);
        hr_text(HF_MS14, fx + fw / 2, ay + SH_PH + 70, t, HC_DIM, "cm", 0);
    }
    { int nm = sh_nmarks();
      if (nm > 0) snprintf(t, sizeof t, "%d / %d   -   %d MARCADA%s", sel + 1, g_sh_n, nm, nm == 1 ? "" : "S");
      else snprintf(t, sizeof t, "%d / %d", sel + 1, g_sh_n);
      hr_text(HF_OM14, fx + fw / 2, ay + SH_PH + 98, t, HC_CY, "cm", 0); }
    if (g_sh_mark[sel]) hr_text(HF_OB17, fx + fw / 2, ay + SH_PH + 128, "MARCADA", HC_CY, "cm", 0);
    hr_shots_btns(0);
}

/* pantalla completa: la captura tal cual (si no cabe en 1280x720, reducida) */
static uint32_t *g_sh_full;
static int g_sh_fw, g_sh_fh;
static const char *g_sh_ferr;

static void shots_full_load(int i)
{
    uint32_t *pix = NULL;
    int w = 0, h = 0;
    free(g_sh_full); g_sh_full = NULL;
    g_sh_ferr = shots_decode(i, &pix, &w, &h, NULL);
    if (g_sh_ferr) return;
    g_sh_full = (uint32_t *)malloc((size_t)HR_W * HR_H * 4);
    if (!g_sh_full) { free(pix); g_sh_ferr = "SIN MEMORIA"; return; }
    sh_box_fit(pix, w, h, HR_W, HR_H, g_sh_full, HR_W, &g_sh_fw, &g_sh_fh);
    free(pix);
}

static void hr_shots_full_draw(int sel)
{
    char t[96];
    int y, px, py;
    memset(g_hr, 0, sizeof g_hr);
    g_hr_on = 1;
    if (g_sh_full) {
        px = (HR_W - g_sh_fw) / 2; py = (HR_H - g_sh_fh) / 2;
        for (y = 0; y < g_sh_fh; y++) memcpy(&g_hr[(py + y) * HR_W + px], &g_sh_full[(size_t)y * HR_W], (size_t)g_sh_fw * 4);
    } else {
        hr_text(HF_OB19, 640, 340, "NO PUDE MOSTRARLA", HC_WARN, "cm", 0);
        if (g_sh_ferr) hr_text(HF_MS15, 640, 380, g_sh_ferr, HC_DIM, "cm", 0);
    }
    hr_rect_a(0, 644, HR_W, 76, 0xFF000000u, 150);             /* franja para los botones */
    snprintf(t, sizeof t, "%d / %d   %s%s   (%d marcadas)", sel + 1, g_sh_n, g_sh_names[sel], g_sh_mark[sel] ? "   [MARCADA]" : "", sh_nmarks());
    hr_rect_a(0, 0, HR_W, 44, 0xFF000000u, 150);
    hr_text(HF_MS15, 640, 22, t, HC_SIL, "cm", 0);
    hr_shots_btns(1);
}

/* v0.3.7: prepara el borrado: las marcadas, o la actual si no hay ninguna. Devuelve el nombre a mostrar. */
static const char *sh_ask_delete(int sel)
{
    int i, nm = sh_nmarks();
    g_sh_deln = nm > 0 ? nm : 1;
    if (nm > 0) for (i = 0; i < g_sh_n; i++) if (g_sh_mark[i]) return g_sh_names[i];
    return g_sh_names[sel];
}

static void ui_shots_hr(void)
{
    enum { VIS = 8 };
    int sel, top = 0, last_sel = -1, hold = 0, full = 0, confirm = 0, msg = 0;
    char m1[96] = "", m2[96] = "";
    const char *dname = "";
    g_stage = "capturas";
    shots_scan();
    sel = g_sh_n > 0 ? g_sh_n - 1 : 0;                         /* empieza en la ultima (la mas nueva de la lista) */
    g_sh_state = 0;
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (msg) {
            if (e & (UI_OK | UI_CANCEL | UI_START)) msg = 0;
        } else if (confirm) {
            if (e & UI_OK) {
                char path[420];
                int i, bad = 0, done = 0, only = sh_nmarks() > 0;
                for (i = 0; i < g_sh_n; i++) {
                    if (only ? !g_sh_mark[i] : i != sel) continue;
                    snprintf(path, sizeof path, "%s/screenshots/%s", g_dir, g_sh_names[i]);
                    if (remove(path) == 0) { done++; logf_("capturas: borrada %s", path); }
                    else { bad++; logf_("AVISO: capturas: no pude borrar %s (errno=%d)", path, errno); }
                }
                shots_scan();                                  /* tambien quita las marcas */
                if (sel >= g_sh_n) sel = g_sh_n - 1;
                if (sel < 0) sel = 0;
                last_sel = -1;
                if (g_sh_n == 0) full = 0;
                else if (full) shots_full_load(sel);
                if (bad) { snprintf(m1, sizeof m1, "NO PUDE BORRAR %d CAPTURA%s", bad, bad == 1 ? "" : "S"); m2[0] = 0; msg = 1; }
                confirm = 0;
            } else if (e & UI_CANCEL) confirm = 0;
        } else if (full) {
            if (e & UI_CANCEL) { full = 0; free(g_sh_full); g_sh_full = NULL; last_sel = -1; }   /* al volver se carga la vista previa */
            else if (e & (UI_LEFT | UI_RIGHT | UI_UP | UI_DOWN)) {
                sel = (e & (UI_RIGHT | UI_DOWN)) ? (sel + 1) % g_sh_n : (sel + g_sh_n - 1) % g_sh_n;
                shots_full_load(sel);
            } else if (e & UI_R1) g_sh_mark[sel] = !g_sh_mark[sel];
            else if (e & UI_SQUARE) { dname = sh_ask_delete(sel); confirm = 1; }
            else if (e & UI_TRI) { shots_to_usb(m1, m2, sizeof m1); msg = 1; ui_prime(); }
        } else {
            if (e & UI_CANCEL) break;
            if (g_sh_n > 0) {
                if (e & UI_UP)    sel = (sel + g_sh_n - 1) % g_sh_n;
                if (e & UI_DOWN)  sel = (sel + 1) % g_sh_n;
                if (e & UI_LEFT)  sel = sel - 8 < 0 ? 0 : sel - 8;
                if (e & UI_RIGHT) sel = sel + 8 >= g_sh_n ? g_sh_n - 1 : sel + 8;
                if (e & (UI_OK | UI_START)) { full = 1; shots_full_load(sel); }
                else if (e & UI_R1) g_sh_mark[sel] = !g_sh_mark[sel];
                else if (e & UI_SQUARE) { dname = sh_ask_delete(sel); confirm = 1; }
                else if (e & UI_TRI) { shots_to_usb(m1, m2, sizeof m1); msg = 1; ui_prime(); }
            } else if (e & (UI_OK | UI_START)) break;
        }
        if (g_sh_n > 0) {
            if (sel < top) top = sel;
            if (sel >= top + VIS) top = sel - VIS + 1;
            if (top > 0 && top + VIS > g_sh_n) top = g_sh_n > VIS ? g_sh_n - VIS : 0;
            if (sel != last_sel) { last_sel = sel; hold = 0; g_sh_state = 0; }
            else if (hold < 1000) hold++;
            if (hold == 10 && !full) shots_preview(sel);          /* la vista previa se carga cuando el cursor se queda quieto */
        }
        g_sh_nobtn = confirm || msg;
        if (full && g_sh_n > 0) hr_shots_full_draw(sel); else hr_shots_draw(sel, top, VIS);
        g_sh_nobtn = 0;
        if (confirm) hr_shots_popup(1, dname, NULL);
        else if (msg) hr_shots_popup(2, m1, m2);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    free(g_sh_full); g_sh_full = NULL;
}

/* ------------------------------------------------------------------ */
/* v0.3.5: trucos (solo en SOLO; online siempre apagados)                                                                 */
/* USRDIR/cheats/<ROM sin extension>.cht (formato de RetroArch: cheatN_desc / cheatN_code / cheatN_enable)               */
/* o <ROM>.txt (una linea por truco: CODIGO descripcion; # = comentario). Varios codigos se unen con +.                  */
/* Codigos de Snes9x: Game Genie (XXXX-XXXX), Pro Action Replay (8 hex) y Gold Finger (14 hex).                          */
/* Lo activado se recuerda en cheats/<ROM>.on (numeros de los trucos activos).                                           */
/* ------------------------------------------------------------------ */
#define CHT_MAX   100
#define CHT_CODES 150                         /* tope del nucleo (MAX_CHEATS de Snes9x 2010) */
typedef struct { char desc[80]; char code[256]; int on, valid; } Cheat;
static Cheat g_cht[CHT_MAX];
static int   g_cht_n;
static char  g_cht_rom[ROM_NAMELEN];          /* ROM de la lista cargada */
static char  g_cht_file[100];                 /* archivo de trucos encontrado (solo el nombre) */
static char  g_cht_base[ROM_NAMELEN];

static int cht_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'); }

/* deja el codigo como lo espera Snes9x (mayusculas, sin espacios, PAR "7E0DBE:09" -> "7E0DBE09"). 1 = valido. */
static int cht_norm(const char *in, char *out, size_t cap)
{
    size_t n = 0, i;
    int allhex = 1;
    for (; *in && n + 1 < cap; in++) {
        char c = *in;
        if (c == ' ' || c == '\t' || c == ':') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        out[n++] = c;
    }
    out[n] = 0;
    for (i = 0; i < n; i++) if (!cht_hex(out[i])) allhex = 0;
    if (n == 9 && out[4] == '-') {                              /* Game Genie */
        for (i = 0; i < 9; i++) if (i != 4 && !cht_hex(out[i])) return 0;
        return 1;
    }
    if (n == 8 && allhex) return 1;                             /* Pro Action Replay */
    if (n == 14 && allhex) return 1;                            /* Gold Finger */
    return 0;
}

/* revisa todos los codigos de un truco (unidos con +). Devuelve cuantos son (0 = alguno no vale). */
static int cht_check(const char *code)
{
    char part[64], nz[64];
    int cnt = 0;
    const char *p = code;
    while (*p) {
        size_t k = 0;
        while (*p == '+' || *p == ' ') p++;
        if (!*p) break;
        while (*p && *p != '+' && k + 1 < sizeof part) part[k++] = *p++;
        part[k] = 0;
        if (*p && *p != '+') return 0;                          /* codigo demasiado largo */
        if (!cht_norm(part, nz, sizeof nz)) return 0;
        cnt++;
    }
    return cnt;
}

static void cht_unquote(char *v)
{
    size_t n;
    while (*v == ' ' || *v == '\t') memmove(v, v + 1, strlen(v));
    n = strlen(v);
    while (n > 0 && (v[n - 1] == ' ' || v[n - 1] == '\t' || v[n - 1] == '\r' || v[n - 1] == '\n')) v[--n] = 0;
    if (n >= 2 && v[0] == '"' && v[n - 1] == '"') { memmove(v, v + 1, n - 2); v[n - 2] = 0; }
}

/* lee el texto 'buf' (termina en 0) como .cht (fmt 1) o .txt (fmt 0) */
static void cht_parse(char *buf, int fmt)
{
    char *line = buf;
    g_cht_n = 0;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (fmt == 1) {
            char *eq = strchr(line, '='), key[48];
            int idx;
            if (eq) {
                size_t kl = (size_t)(eq - line);
                char *v = eq + 1;
                if (kl >= sizeof key) kl = sizeof key - 1;
                memcpy(key, line, kl); key[kl] = 0;
                cht_unquote(key);
                cht_unquote(v);
                if (!strncmp(key, "cheat", 5) && key[5] >= '0' && key[5] <= '9') {
                    char *us;
                    idx = atoi(key + 5);
                    us = strchr(key, '_');
                    if (idx >= 0 && idx < CHT_MAX && us) {
                        Cheat *c = &g_cht[idx];
                        if (idx >= g_cht_n) { int j; for (j = g_cht_n; j <= idx; j++) memset(&g_cht[j], 0, sizeof g_cht[j]); g_cht_n = idx + 1; }
                        if (!strcmp(us, "_desc")) snprintf(c->desc, sizeof c->desc, "%s", v);
                        else if (!strcmp(us, "_code")) snprintf(c->code, sizeof c->code, "%s", v);
                        else if (!strcmp(us, "_enable")) c->on = !strcmp(v, "true") || !strcmp(v, "1");
                    }
                }
            }
        } else {
            char *p = line, *sp;
            while (*p == ' ' || *p == '\t') p++;
            if (*p && *p != '#' && *p != '\r' && g_cht_n < CHT_MAX) {
                Cheat *c = &g_cht[g_cht_n];
                memset(c, 0, sizeof *c);
                sp = p;
                while (*sp && *sp != ' ' && *sp != '\t' && *sp != '\r') sp++;
                snprintf(c->code, sizeof c->code, "%.*s", (int)(sp - p), p);
                snprintf(c->desc, sizeof c->desc, "%s", sp);
                cht_unquote(c->desc);
                g_cht_n++;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    {
        int i;
        for (i = 0; i < g_cht_n; i++) {
            Cheat *c = &g_cht[i];
            c->valid = cht_check(c->code) > 0;
            if (!c->valid) c->on = 0;
            if (!c->desc[0]) snprintf(c->desc, sizeof c->desc, "%s", c->code[0] ? c->code : "(sin nombre)");
        }
    }
}

/* busca cheats/<base>.cht o .txt (sin importar mayusculas) y lo carga; luego lo activado de <base>.on */
static void cheats_load(void)
{
    char path[420];
    DIR *d;
    struct dirent *e;
    int fmt = -1, i;
    uint8_t *buf = NULL;
    size_t bs = 0;
    snprintf(g_cht_rom, sizeof g_cht_rom, "%s", g_rom_name);
    g_cht_n = 0; g_cht_file[0] = 0;
    hr_rom_base(g_rom_name, g_cht_base, sizeof g_cht_base);
    snprintf(path, sizeof path, "%s/cheats", g_dir);
    d = opendir(path);
    if (!d) { mkdir(path, 0777); logf_("trucos: carpeta creada: %s", path); return; }
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name), bl = strlen(g_cht_base);
        if (n == bl + 4 && n < sizeof g_cht_file) {
            char t[ROM_NAMELEN];
            memcpy(t, e->d_name, bl); t[bl] = 0;
            if (!hr_ieq(t, g_cht_base)) continue;
            if (hr_ieq(e->d_name + bl, ".cht")) { fmt = 1; memcpy(g_cht_file, e->d_name, n + 1); }
            else if (hr_ieq(e->d_name + bl, ".txt") && fmt < 0) { fmt = 0; memcpy(g_cht_file, e->d_name, n + 1); }
        }
    }
    closedir(d);
    if (fmt < 0) { logf_("trucos: no hay cheats/%s.cht ni .txt", g_cht_base); return; }
    snprintf(path, sizeof path, "%s/cheats/%s", g_dir, g_cht_file);
    if (!read_whole_file(path, &buf, &bs) || bs > 1024u * 1024u) { free(buf); logf_("AVISO: trucos: no pude leer %s", path); g_cht_file[0] = 0; return; }
    {
        char *tx = (char *)malloc(bs + 1);
        if (!tx) { free(buf); return; }
        memcpy(tx, buf, bs); tx[bs] = 0;
        free(buf);
        cht_parse(tx, fmt);
        free(tx);
    }
    /* lo que el jugador dejo activado la ultima vez (si existe, manda sobre los _enable del archivo) */
    snprintf(path, sizeof path, "%s/cheats/%s.on", g_dir, g_cht_base);
    if (read_whole_file(path, &buf, &bs)) {
        char *tx = (char *)malloc(bs + 1);
        if (tx) {
            char *p = tx;
            memcpy(tx, buf, bs); tx[bs] = 0;
            for (i = 0; i < g_cht_n; i++) g_cht[i].on = 0;
            while (*p) {
                while (*p && (*p < '0' || *p > '9')) p++;
                if (!*p) break;
                i = atoi(p);
                if (i >= 0 && i < g_cht_n && g_cht[i].valid) g_cht[i].on = 1;
                while (*p >= '0' && *p <= '9') p++;
            }
            free(tx);
        }
        free(buf);
    }
    {
        int nv = 0, no = 0;
        for (i = 0; i < g_cht_n; i++) { nv += g_cht[i].valid; no += g_cht[i].on; }
        logf_("trucos: cheats/%s: %d trucos (%d validos, %d activos)", g_cht_file, g_cht_n, nv, no);
    }
}

static void cheats_save_on(void)
{
    char path[420], tmp[430];
    FILE *f;
    int i;
    if (!g_cht_n) return;
    snprintf(path, sizeof path, "%s/cheats/%s.on", g_dir, g_cht_base);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f) { logf_("AVISO: trucos: no pude guardar %s", path); return; }
    fprintf(f, "# MegaGenesis: trucos activos (numeros de la lista de %s)\n", g_cht_file);
    for (i = 0; i < g_cht_n; i++) if (g_cht[i].on) fprintf(f, "%d\n", i);
    fclose(f);
    remove(path);
    rename(tmp, path);
}

/* pone en el nucleo los trucos activos (indices seguidos 0,1,2...: Snes9x ignora los desordenados). Devuelve cuantos codigos. */
static int cheats_apply(void)
{
    int i, idx = 0;
    if (g_cht_applied) { retro_cheat_reset(); g_cht_applied = 0; }
    for (i = 0; i < g_cht_n; i++) {
        const char *p = g_cht[i].code;
        if (!g_cht[i].on || !g_cht[i].valid) continue;
        while (*p && idx < CHT_CODES) {
            char part[64], nz[64];
            size_t k = 0;
            while (*p == '+' || *p == ' ') p++;
            if (!*p) break;
            while (*p && *p != '+' && k + 1 < sizeof part) part[k++] = *p++;
            part[k] = 0;
            if (cht_norm(part, nz, sizeof nz)) { retro_cheat_set((unsigned)idx, true, nz); idx++; }
        }
    }
    if (idx) g_cht_applied = 1;
    logf_("trucos: %d codigos puestos en el nucleo", idx);
    return idx;
}

static void cheats_session_start(void)
{
    int i, on = 0;
    cheats_load();
    for (i = 0; i < g_cht_n; i++) on += g_cht[i].on;
    if (on) { char t[48]; cheats_apply(); snprintf(t, sizeof t, "TRUCOS ACTIVOS: %d", on); toast(t); }
}

static void hr_cheats_draw(int sel, int top, int vis)
{
    int i, x0 = 120, y0 = 156, w = 1040, h = 50, g = 6, on = 0;
    char sub[160], fit[200];
    hr_begin();
    for (i = 0; i < g_cht_n; i++) on += g_cht[i].on;
    if (g_cht_file[0]) snprintf(sub, sizeof sub, "cheats/%s  -  %d truco%s  -  %d activo%s", g_cht_file, g_cht_n, g_cht_n == 1 ? "" : "s", on, on == 1 ? "" : "s");
    else snprintf(sub, sizeof sub, "Solo en SOLO: en online van apagados");
    hr_head("TRUCOS", sub);
    if (g_cht_n == 0) {
        HrBtn bt[1] = { { 1, "VOLVER" } };
        char t[160];
        hr_card(200, 190, 880, 300, 28, 0);
        hr_text(HF_OB19, 640, 256, "NO HAY TRUCOS PARA ESTE JUEGO", HC_WHITE, "cm", 0);
        snprintf(t, sizeof t, "cheats/%s.cht", g_cht_base);
        hr_fit(HF_OB17, t, 820, fit, sizeof fit);
        hr_text(HF_OB17, 640, 310, fit, HC_CY, "cm", 0);
        hr_text(HF_MS15, 640, 360, "Formato .cht de RetroArch (Sega), con el mismo nombre de la ROM.", HC_TXT, "cm", 0);
        hr_text(HF_MS15, 640, 392, "O un .txt con una línea por truco: CÓDIGO descripción", HC_TXT, "cm", 0);
        hr_text(HF_MS14, 640, 432, "Game Genie (XXXX-XXXX), Pro Action Replay (8 cifras) o Gold Finger", HC_DIM, "cm", 0);
        hr_btns(bt, 1, NULL);
        return;
    }
    for (i = 0; i < vis && top + i < g_cht_n; i++) {
        int k = top + i, y = y0 + i * (h + g), s = k == sel;
        Cheat *c = &g_cht[k];
        hr_card(x0, y, w, h, 12, s);
        hr_fit(s ? HF_OB17 : HF_OM16, c->desc, w - 260, fit, sizeof fit);
        hr_text(s ? HF_OB17 : HF_OM16, x0 + 30, y + h / 2, fit, !c->valid ? HC_LOCKS : s ? HC_WHITE : HC_SIL, "lm", 0);
        if (!c->valid) hr_text(HF_MS14, x0 + w - 30, y + h / 2, "CÓDIGO NO VÁLIDO", HC_WARN, "rm", 0);
        else hr_text(HF_OB17, x0 + w - 30, y + h / 2, c->on ? "ACTIVADO" : "NO", c->on ? HC_CY : HC_DIM, "rm", 0);
    }
    if (top > 0) hr_tri(1180, y0 + 14, 12, 0, HC_CY);
    if (top + vis < g_cht_n) hr_tri(1180, y0 + vis * (h + g) - g - 14, 12, 1, HC_CY);
    {
        HrBtn bt[2] = { { 0, "ACTIVAR / QUITAR" }, { 1, "VOLVER" } };
        hr_btns(bt, 2, "Se aplican al volver");
    }
}

/* lista de trucos (desde el menu R3, solo SOLO). Al volver se aplican y se guardan. note = resumen para el menu. */
static void cheats_menu(char *note, size_t cap)
{
    enum { VIS = 8 };
    int sel = 0, top = 0, changed = 0, i, on = 0;
    const char *st0 = g_stage;
    g_stage = "trucos";
    cheats_load();
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_CANCEL) break;
        if (g_cht_n > 0) {
            if (e & UI_UP)    sel = (sel + g_cht_n - 1) % g_cht_n;
            if (e & UI_DOWN)  sel = (sel + 1) % g_cht_n;
            if (e & UI_LEFT)  sel = sel - 8 < 0 ? 0 : sel - 8;
            if (e & UI_RIGHT) sel = sel + 8 >= g_cht_n ? g_cht_n - 1 : sel + 8;
            if ((e & UI_OK) && g_cht[sel].valid) { g_cht[sel].on ^= 1; changed = 1; }
            if (sel < top) top = sel;
            if (sel >= top + VIS) top = sel - VIS + 1;
        } else if (e & (UI_OK | UI_START)) break;
        hr_cheats_draw(sel, top, VIS);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    for (i = 0; i < g_cht_n; i++) on += g_cht[i].on;
    note[0] = 0;
    if (changed) {
        cheats_save_on();
        cheats_apply();
        snprintf(note, cap, "TRUCOS ACTIVOS: %d", on);
    } else if (g_cht_n) snprintf(note, cap, "TRUCOS ACTIVOS: %d", on);
    g_stage = st0;
}

/* ---- pantallas con su propio bucle (se usan en lugar de las de siempre cuando hr_usable()) ---- */
/* v0.3.9: con pick_only = 1 (el host en plena partida online) NO se carga nada: deja nombre, CRC32 y tamano de la ROM elegida en
 * g_pick_* y devuelve 1; la partida sigue en marcha por debajo (ver gsw_ask_host). */
static int ui_rom_select_hr(int pick_only)
{
    enum { VIS = 8 };
    int sel = 0, top = 0, i, last_sel = -1, hold = 0;
    uint32_t ka = now_ms();
    g_stage = "elegir-rom";
    roms_scan();
    hr_cov_scan();
    g_cov_state = 0;
    for (i = 0; i < g_nroms; i++) if (g_rom_name[0] && !strcmp(g_roms[i].name, g_rom_name)) sel = i;
    while (g_running) {
        uint16_t e;
        pump();
        if (pick_only && g_net >= 0 && (uint32_t)(now_ms() - ka) >= 2000) {      /* "sigo aqui" cada 2 s: el otro lado espera mi entrada */
            Msg kp;
            memset(&kp, 0, sizeof kp);
            kp.type = M_PING;
            net_send(&kp);
            ka = now_ms();
        }
        e = ui_edges();
        if (e & UI_CANCEL) return 0;
        if (g_nroms > 0) {
            if (e & UI_UP)    sel = (sel + g_nroms - 1) % g_nroms;
            if (e & UI_DOWN)  sel = (sel + 1) % g_nroms;
            if (e & UI_LEFT)  sel = sel - 10 < 0 ? 0 : sel - 10;
            if (e & UI_RIGHT) sel = sel + 10 >= g_nroms ? g_nroms - 1 : sel + 10;
            if ((e & (UI_OK | UI_START)) && pick_only) {
                uint8_t *pb = NULL;
                size_t pbs = 0;
                char prp[420];
                snprintf(prp, sizeof prp, "%s/roms/%s", g_dir, g_roms[sel].name);
                if (read_rom_file(prp, &pb, &pbs, NULL, 0)) {
                    g_pick_crc = snes_crc(pb, pbs); g_pick_size = (uint32_t)pbs;
                    snprintf(g_pick_name, sizeof g_pick_name, "%s", g_roms[sel].name);
                    free(pb);
                    return 1;
                }
                ui_message("NO PUDE LEER LA ROM", g_roms[sel].name, 300);
            } else
            if (e & (UI_OK | UI_START)) {
                ui_show("CARGANDO ROM...", g_roms[sel].name, NULL);
                if (rom_load(sel)) {
                    snprintf(g_last_rom, sizeof g_last_rom, "%s", g_rom_name);
                    opts_save();
                    return 1;
                }
                ui_message(g_rom_why[0] ? g_rom_why : "NO PUDE LEER LA ROM", g_roms[sel].name, 300);
            }
            if (sel < top) top = sel;
            if (sel >= top + VIS) top = sel - VIS + 1;
            if (sel != last_sel) { last_sel = sel; hold = 0; g_cov_state = 0; }
            else if (hold < 1000) hold++;
            if (hold == 12) {
                if (!g_roms[sel].has_crc) {
                    uint8_t *b = NULL;
                    size_t bs = 0;
                    char rp[420];
                    snprintf(rp, sizeof rp, "%s/roms/%s", g_dir, g_roms[sel].name);
                    if (read_rom_file(rp, &b, &bs, NULL, 0)) { g_roms[sel].crc = snes_crc(b, bs); g_roms[sel].has_crc = 1; free(b); }
                }
                hr_cov_load(g_roms[sel].name);       /* la caratula se carga cuando el cursor se queda quieto (no al pasar rapido) */
            }
        }
        hr_rom_draw(sel, top, VIS);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return 0;
}

static void ui_options_hr(void)
{
    int sel = 0;
    g_stage = "opciones";
    ui_prime();
    while (g_running) {
        uint16_t e;
        int dl = 0;
        pump();
        e = ui_edges();
        if (e & UI_UP)   sel = (sel + 4) % 5;
        if (e & UI_DOWN) sel = (sel + 1) % 5;
        if (e & UI_CANCEL) break;
        if (e & UI_LEFT) dl = -1;
        if (e & (UI_RIGHT | UI_OK)) dl = 1;
        if (sel == 4) { if (e & (UI_OK | UI_START)) break; }
        else if (sel == 3) { if (e & (UI_OK | UI_START)) { ui_shots_hr(); g_stage = "opciones"; ui_prime(); } }
        else if (dl) {
            if (sel == 0) g_screen = (g_screen + (dl > 0 ? 1 : 2)) % 3;
            else if (sel == 1) { g_volume += dl * 10; if (g_volume < 0) g_volume = 0; if (g_volume > 100) g_volume = 100; }
            else g_netinfo = (g_netinfo + (dl > 0 ? 1 : 2)) % 3;
            opts_save();
        }
        hr_opt_draw(sel);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    logf_("opciones: pantalla=%s volumen=%d info de red=%d", screen_names[g_screen], g_volume, g_netinfo);
}

static int ui_menu4_hr(void)
{
    int sel = 0;
    g_stage = "menu-2vs2";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & (UI_LEFT | UI_UP | UI_RIGHT | UI_DOWN)) sel ^= 1;
        if (e & UI_CANCEL) return -1;
        if (e & (UI_OK | UI_START)) return sel == 0 ? MODE_HOST : MODE_JOIN;
        hr_menu4_draw(sel);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return -1;
}

static int ui_menu_hr(void)
{
    static const int modes6[6] = { MODE_ROM, MODE_HOST1, MODE_JOIN1, MODE_SOLO, -2, MODE_OPT };
    static const int from_old[7] = { 0, 3, 1, 2, 4, 4, 5 };      /* orden de la lista vieja -> tarjeta */
    static const int to_old[6] = { 0, 2, 3, 1, 4, 6 };           /* tarjeta -> orden de la lista vieja (g_menu_sel) */
    int sel = from_old[(g_menu_sel >= 0 && g_menu_sel < 7) ? g_menu_sel : 0];
    g_stage = "menu";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_LEFT)  sel = (sel / 3) * 3 + (sel % 3 + 2) % 3;
        if (e & UI_RIGHT) sel = (sel / 3) * 3 + (sel % 3 + 1) % 3;
        if (e & (UI_UP | UI_DOWN)) sel = (sel + 3) % 6;
        g_menu_sel = to_old[sel];
        if (e & UI_CANCEL) {
            logf_("salida al XMB pedida con O en el menu principal");
            g_running = 0;
            return -1;
        }
        if (e & (UI_OK | UI_START)) {
            if (modes6[sel] != MODE_ROM && modes6[sel] != MODE_OPT && !g_rom) ui_message("PRIMERO ELIGE UNA ROM", "OPCION: ELEGIR ROM", 120);
            else if (modes6[sel] == -2) {
                int m = ui_menu4_hr();
                if (m >= 0) { g_menu_sel = m == MODE_HOST ? 4 : 5; return m; }
                ui_prime();
                g_stage = "menu";
            } else return modes6[sel];
        }
        hr_menu_draw(sel, g_rom != NULL, g_rom_name);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return -1;
}

static void ui_show(const char *l1, const char *l2, const char *l3)
{
    if (hr_usable()) { hr_show_draw(l1, l2, l3); present(); return; }
    ui_clear();
    ui_center(20, "MEGAGENESIS V0.2", 2, 0xFFFFD040);
    if (l1) ui_center(90, l1, 1, 0xFFFFFFFF);
    if (l2) ui_center(110, l2, 1, 0xFFC0C0FF);
    if (l3) ui_center(130, l3, 1, 0xFFC0C0FF);
    present();
}

static void ui_message(const char *l1, const char *l2, int frames)
{
    int i;
    for (i = 0; i < frames && g_running; i++) {
        uint16_t e;
        pump();
        ui_show(l1, l2, NULL);
        e = ui_edges();
        if (i > 60 && (e & (UI_OK | UI_CANCEL | UI_START))) break;   /* ~1 s minimo en pantalla */
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
}

/* Copia 'src' en 'dst' (cap bytes) acortando con "..." si no cabe en 'maxc' caracteres */
static void fit_name(char *dst, size_t cap, const char *src, int maxc)
{
    size_t n = strlen(src);
    if ((int)n <= maxc && n < cap) { snprintf(dst, cap, "%s", src); return; }
    if ((size_t)maxc >= cap) maxc = (int)cap - 1;
    memcpy(dst, src, (size_t)maxc);
    dst[maxc] = 0;
    if (maxc >= 3) { dst[maxc - 3] = '.'; dst[maxc - 2] = '.'; dst[maxc - 1] = '.'; }
}

/* Selector de ROM: lista de USRDIR/roms. 1 = eligio y cargo una ROM, 0 = volvio sin elegir */
static int ui_rom_select(int pick_only)
{
    enum { VIS = 9 };
    if (hr_usable()) return ui_rom_select_hr(pick_only);
    int sel = 0, top = 0, i, last_sel = -1, hold = 0;
    uint32_t ka = now_ms();
    g_stage = "elegir-rom";
    roms_scan();
    for (i = 0; i < g_nroms; i++) if (g_rom_name[0] && !strcmp(g_roms[i].name, g_rom_name)) sel = i;
    while (g_running) {
        uint16_t e;
        char line[64], nm[48];
        pump();
        if (pick_only && g_net >= 0 && (uint32_t)(now_ms() - ka) >= 2000) {      /* "sigo aqui" cada 2 s: el otro lado espera mi entrada */
            Msg kp;
            memset(&kp, 0, sizeof kp);
            kp.type = M_PING;
            net_send(&kp);
            ka = now_ms();
        }
        e = ui_edges();
        if (e & UI_CANCEL) return 0;
        if (g_nroms > 0) {
            if (e & UI_UP)    sel = (sel + g_nroms - 1) % g_nroms;
            if (e & UI_DOWN)  sel = (sel + 1) % g_nroms;
            if (e & UI_LEFT)  sel = sel - 10 < 0 ? 0 : sel - 10;
            if (e & UI_RIGHT) sel = sel + 10 >= g_nroms ? g_nroms - 1 : sel + 10;
            if ((e & (UI_OK | UI_START)) && pick_only) {
                uint8_t *pb = NULL;
                size_t pbs = 0;
                char prp[420];
                snprintf(prp, sizeof prp, "%s/roms/%s", g_dir, g_roms[sel].name);
                if (read_rom_file(prp, &pb, &pbs, NULL, 0)) {
                    g_pick_crc = snes_crc(pb, pbs); g_pick_size = (uint32_t)pbs;
                    snprintf(g_pick_name, sizeof g_pick_name, "%s", g_roms[sel].name);
                    free(pb);
                    return 1;
                }
                ui_message("NO PUDE LEER LA ROM", g_roms[sel].name, 300);
            } else
            if (e & (UI_OK | UI_START)) {
                ui_show("CARGANDO ROM...", g_roms[sel].name, NULL);
                if (rom_load(sel)) {
                    snprintf(g_last_rom, sizeof g_last_rom, "%s", g_rom_name);     /* v1.9: la recuerda para la proxima vez */
                    opts_save();
                    return 1;
                }
                ui_message(g_rom_why[0] ? g_rom_why : "NO PUDE LEER LA ROM", g_roms[sel].name, 300);
            }
            if (sel < top) top = sel;
            if (sel >= top + VIS) top = sel - VIS + 1;
            /* v1.9: el CRC32 se calcula cuando el cursor se queda ~0,2 s sobre una ROM (no al pasar rapido) */
            if (sel != last_sel) { last_sel = sel; hold = 0; }
            else if (hold < 1000) hold++;
            if (hold == 12 && !g_roms[sel].has_crc) {
                uint8_t *b = NULL;
                size_t bs = 0;
                char rp[420];
                snprintf(rp, sizeof rp, "%s/roms/%s", g_dir, g_roms[sel].name);
                if (read_rom_file(rp, &b, &bs, NULL, 0)) { g_roms[sel].crc = snes_crc(b, bs); g_roms[sel].has_crc = 1; free(b); }
            }
        }
        ui_clear();
        ui_center(14, "ELEGIR ROM", 2, 0xFFFFD040);
        if (g_nroms == 0) {
            ui_center(80, "NO HAY ROMS EN LA CARPETA:", 1, 0xFFFFFFFF);
            ui_center(100, "MEGA00001/USRDIR/ROMS", 1, 0xFFC0C0FF);
            ui_center(124, "PON AHI TUS ROMS (.SFC O .SMC)", 1, 0xFFC0C0FF);
            ui_center(140, "Y VUELVE A ENTRAR AQUI", 1, 0xFFC0C0FF);
        } else {
            snprintf(line, sizeof line, "%d / %d", sel + 1, g_nroms);
            ui_center(38, line, 1, 0xFFC0C0FF);
            for (i = 0; i < VIS && top + i < g_nroms; i++) {
                int k = top + i;
                fit_name(nm, sizeof nm, g_roms[k].name, 38);
                snprintf(line, sizeof line, "%s %s", k == sel ? ">" : " ", nm);
                ui_text(8, 52 + i * 12, line, 1, k == sel ? 0xFFFFFFFF : 0xFF8080A0);
            }
            if (top > 0)              ui_text(244, 52, "^", 1, 0xFFC0C0FF);
            if (top + VIS < g_nroms)  ui_text(244, 52 + (VIS - 1) * 12, "V", 1, 0xFFC0C0FF);
            {
                /* v1.9: nombre completo de la ROM marcada (hasta 2 lineas de 40 letras), tamano y CRC32 */
                const char *full = g_roms[sel].name;
                size_t fl = strlen(full);
                char l1[48], l2[48], l3[64], crc[12];
                snprintf(l1, sizeof l1, "%.40s", full);
                if (fl > 40) fit_name(l2, sizeof l2, full + 40, 40); else l2[0] = 0;
                if (g_roms[sel].has_crc) snprintf(crc, sizeof crc, "%08X", (unsigned)g_roms[sel].crc); else snprintf(crc, sizeof crc, "........");
                snprintf(l3, sizeof l3, "%u KB    CRC32 %s", (unsigned)((g_roms[sel].size + 512) / 1024), crc);
                ui_text(8, 164, l1, 1, 0xFFFFD040);
                if (l2[0]) ui_text(8, 175, l2, 1, 0xFFFFD040);
                ui_text(8, 188, l3, 1, 0xFFC0C0FF);
            }
        }
        if (g_nroms) ui_center(204, "IZQ/DER: SALTAR 10", 1, 0xFF8080A0);
        ui_center(218, g_nroms ? "X: ELEGIR   O: VOLVER" : "O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return 0;
}

/* v1.8.2: OPCIONES > PANTALLA. El modo se aplica en el acto al mover el cursor (esta misma pantalla ya sale con el modo elegido) */
static void ui_opt_screen(void)
{
    static const char *desc[3] = { "PIXELES CUADRADOS (COMO SIEMPRE)", "PROPORCION DE TV 4:3", "ESTIRADA A PANTALLA ANCHA 16:9" };
    int i;
    g_stage = "opciones-pantalla";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_UP)   { g_screen = (g_screen + 2) % 3; opts_save(); }
        if (e & UI_DOWN) { g_screen = (g_screen + 1) % 3; opts_save(); }
        if (e & (UI_OK | UI_CANCEL | UI_START)) break;
        ui_clear();
        ui_center(20, "PANTALLA", 2, 0xFFFFD040);
        ui_center(46, "SOLO CAMBIA LA IMAGEN DEL JUEGO", 1, 0xFFC0C0FF);
        for (i = 0; i < 3; i++) {
            char line[48];
            snprintf(line, sizeof line, "%s %s", i == g_screen ? ">" : " ", screen_names[i]);
            ui_center(78 + i * 22, line, 1, i == g_screen ? 0xFFFFFFFF : 0xFF8080A0);
        }
        ui_center(150, desc[g_screen], 1, 0xFF80FF80);
        if (!g_cfg.render) ui_center(170, "AVISO: EL MODO GPU NO USA ESTO", 1, 0xFFFFC040);
        ui_center(200, "ARRIBA/ABAJO: ELEGIR", 1, 0xFF8080A0);
        ui_center(214, "X / O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    logf_("opciones: pantalla = %s", screen_names[g_screen]);
}

/* v1.8.2: OPCIONES > MANDOS > MANDO n: un boton de la PS3 por cada boton del NES, y turbo A / turbo B.
 * IZQ/DER cambia el boton de la fila marcada y SALTA los que ya usa otra fila (no mueve botones ajenos). */


/* v1.9: OPCIONES > SONIDO (volumen 0 a 100, de 10 en 10; se guarda solo). En el menu no suena nada: se oye al jugar. */
static void ui_opt_sound(void)
{
    int i;
    g_stage = "opciones-sonido";
    ui_prime();
    while (g_running) {
        uint16_t e;
        char line[48], bar[16];
        pump();
        e = ui_edges();
        if (e & (UI_LEFT | UI_DOWN))  { g_volume = g_volume - 10 < 0 ? 0 : g_volume - 10; opts_save(); }
        if (e & (UI_RIGHT | UI_UP))   { g_volume = g_volume + 10 > 100 ? 100 : g_volume + 10; opts_save(); }
        if (e & (UI_OK | UI_CANCEL | UI_START)) break;
        ui_clear();
        ui_center(20, "SONIDO", 2, 0xFFFFD040);
        snprintf(line, sizeof line, "VOLUMEN  %d%%", g_volume);
        ui_center(76, line, 2, 0xFFFFFFFF);
        for (i = 0; i < 10; i++) bar[i] = (char)(i < g_volume / 10 ? '#' : '-');
        bar[10] = 0;
        ui_center(108, bar, 2, 0xFF80FF80);
        ui_center(140, g_volume == 0 ? "SILENCIO" : "100% ES EL VOLUMEN DE SIEMPRE", 1, 0xFFC0C0FF);
        if (!g_cfg.audio) ui_center(158, "AVISO: SONIDO APAGADO (R2 AL ABRIR)", 1, 0xFFFFC040);
        ui_center(190, "IZQ/DER: BAJAR / SUBIR", 1, 0xFF8080A0);
        ui_center(204, "X / O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    logf_("opciones: volumen = %d", g_volume);
}

/* v1.9: OPCIONES > INFO DE RED: que se ve arriba a la izquierda durante una partida online (no cambia la red, solo lo que se dibuja) */
static void ui_opt_netinfo(void)
{
    static const char *names[3] = { "SOLO AL INICIO (5 S)", "SIEMPRE", "NO MOSTRAR" };
    static const char *desc[3] = { "COMO HASTA AHORA", "DELAY, FPS Y TRABAS EN VIVO", "SOLO SALE EL AVISO ROJO DE DESYNC" };
    int i;
    g_stage = "opciones-info-red";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_UP)   { g_netinfo = (g_netinfo + 2) % 3; opts_save(); }
        if (e & UI_DOWN) { g_netinfo = (g_netinfo + 1) % 3; opts_save(); }
        if (e & (UI_OK | UI_CANCEL | UI_START)) break;
        ui_clear();
        ui_center(20, "INFO DE RED", 2, 0xFFFFD040);
        ui_center(46, "EN PARTIDA ONLINE (ARRIBA A LA IZQUIERDA)", 1, 0xFFC0C0FF);
        for (i = 0; i < 3; i++) {
            char line[48];
            snprintf(line, sizeof line, "%s %s", i == g_netinfo ? ">" : " ", names[i]);
            ui_center(84 + i * 22, line, 1, i == g_netinfo ? 0xFFFFFFFF : 0xFF8080A0);
        }
        ui_center(156, desc[g_netinfo], 1, 0xFF80FF80);
        ui_center(176, "DELAY = CUADROS DE ESPERA (1 CUADRO = 17 MS)", 1, 0xFF8080A0);
        ui_center(190, "TRABAS = CUADROS LENTOS EN EL ULTIMO SEGUNDO", 1, 0xFF8080A0);
        ui_center(210, "ARRIBA/ABAJO   X / O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    logf_("opciones: info de red = %d", g_netinfo);
}

static void ui_options(void)
{
    if (hr_usable()) { ui_options_hr(); return; }
    static const char *items[4] = { "PANTALLA", "SONIDO (VOLUMEN)", "INFO DE RED EN PARTIDA", "VOLVER" };
    int sel = 0, i;
    g_stage = "opciones";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_UP)   sel = (sel + 3) % 4;
        if (e & UI_DOWN) sel = (sel + 1) % 4;
        if (e & UI_CANCEL) break;
        if (e & (UI_OK | UI_START)) {
            if (sel == 0) { ui_opt_screen(); ui_prime(); g_stage = "opciones"; }
            else if (sel == 1) { ui_opt_sound(); ui_prime(); g_stage = "opciones"; }
            else if (sel == 2) { ui_opt_netinfo(); ui_prime(); g_stage = "opciones"; }
            else break;
        }
        ui_clear();
        ui_center(20, "OPCIONES", 2, 0xFFFFD040);
        ui_center(46, "SE GUARDAN SOLAS", 1, 0xFFC0C0FF);
        for (i = 0; i < 4; i++) {
            char line[40];
            snprintf(line, sizeof line, "%s %s", i == sel ? ">" : " ", items[i]);
            ui_center(76 + i * 20, line, 1, i == sel ? 0xFFFFFFFF : 0xFF8080A0);
        }
        ui_center(200, "ARRIBA/ABAJO + X", 1, 0xFF8080A0);
        ui_center(214, "O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
}

static int ui_menu(void)
{
    static const char *items[7] = { "ELEGIR ROM", "SOLO - 2 MANDOS", "CREAR SALA 1 VS 1 (HOST)", "UNIRSE A SALA 1 VS 1",
                                    "CREAR SALA 2 VS 2 (HOST)", "UNIRSE A SALA 2 VS 2", "OPCIONES" };
    static const int modes[7] = { MODE_ROM, MODE_SOLO, MODE_HOST1, MODE_JOIN1, MODE_HOST, MODE_JOIN, MODE_OPT };   /* mismo orden que items */
    int i;
    if (hr_usable()) return ui_menu_hr();
    g_stage = "menu";
    ui_prime();
    while (g_running) {
        uint16_t e;
        char l[80], nm[48];
        pump();
        e = ui_edges();
        if (e & UI_UP)   g_menu_sel = (g_menu_sel + 6) % 7;
        if (e & UI_DOWN) g_menu_sel = (g_menu_sel + 1) % 7;
        if (e & UI_CANCEL) {
            /* v0.2.8: O en el menu principal sale al XMB, sin confirmar (igual que la salida del sistema: g_running = 0) */
            logf_("salida al XMB pedida con O en el menu principal");
            g_running = 0;
            return -1;
        }
        if (e & (UI_OK | UI_START)) {
            /* sin ROM elegida el juego queda en stand-by: solo se puede entrar a ELEGIR ROM y a OPCIONES */
            if (modes[g_menu_sel] != MODE_ROM && modes[g_menu_sel] != MODE_OPT && !g_rom) ui_message("PRIMERO ELIGE UNA ROM", "OPCION: ELEGIR ROM", 120);
            else return modes[g_menu_sel];
        }
        ui_clear();
        ui_center(20, "MEGAGENESIS V0.2", 2, 0xFFFFD040);
        ui_center(46, "SEGA CON NETPLAY PARA PS3", 1, 0xFFC0C0FF);
        if (g_rom) {
            fit_name(nm, sizeof nm, g_rom_name, 34);
            snprintf(l, sizeof l, "ROM: %s", nm);
            ui_center(66, l, 1, 0xFF80FF80);
        } else {
            ui_center(66, "ROM: NINGUNA (ELIGE UNA)", 1, 0xFFFFC040);
        }
        for (i = 0; i < 7; i++) {
            char line[40];
            uint32_t col = i == g_menu_sel ? 0xFFFFFFFF : 0xFF8080A0;
            if (!g_rom && modes[i] != MODE_ROM && modes[i] != MODE_OPT) col = i == g_menu_sel ? 0xFFA0A0B0 : 0xFF505068;   /* bloqueadas sin ROM */
            snprintf(line, sizeof line, "%s %s", i == g_menu_sel ? ">" : " ", items[i]);
            ui_center(84 + i * 14, line, 1, col);
        }
        ui_center(184, "1 VS 1: HOST = MANDO 1 / SE UNE = 2", 1, 0xFF80FF80);
        ui_center(197, "2 VS 2: HOST = 1 Y 2 / SE UNE = 3 Y 4", 1, 0xFF80FF80);
        ui_center(210, "EN PARTIDA: R3 = MENU", 1, 0xFF8080A0);
        ui_center(223, "O: SALIR AL XMB", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return -1;
}

/* v1.8: submenu del modo de 4 jugadores. Devuelve MODE_HOST, MODE_JOIN o -1 (volver). Copia de la idea de ui_menu. */

static int ui_enter_code(char *out)
{
    int d[10], pos = 0, i, saved = 0;
    memset(d, 0, sizeof d);
    /* v0.2.5.1: si hay un codigo guardado de la vez anterior, aparece ya escrito; se confirma con START (no se conecta solo) */
    if (strlen(g_last_code) == 10) {
        for (i = 0; i < 10; i++) d[i] = g_last_code[i] - '0';
        saved = 1;
    }
    while (g_running) {
        uint16_t e;
        char line[40];
        pump();
        e = ui_edges();
        if (e & UI_UP)    { d[pos] = (d[pos] + 1) % 10; saved = 0; }
        if (e & UI_DOWN)  { d[pos] = (d[pos] + 9) % 10; saved = 0; }
        if (e & UI_LEFT)  { if (pos > 0) pos--; }
        if (e & (UI_RIGHT | UI_OK)) { if (pos < 9) pos++; }
        if (e & UI_CANCEL) return 0;
        if (e & UI_START) {
            for (i = 0; i < 10; i++) out[i] = (char)('0' + d[i]);
            out[10] = 0;
            {
                uint32_t vip; int vport;
                if (strcmp(g_last_code, out) != 0 && code_decode(out, &vip, &vport)) {   /* v0.2.5.1: lo recuerda para la proxima vez (aunque se apague la PS3); un codigo invalido no se guarda */
                    snprintf(g_last_code, sizeof g_last_code, "%.10s", out);
                    opts_save();
                    logf_("codigo de sala guardado en opciones.txt");
                }
            }
            return 1;
        }
if (hr_usable()) {
            hr_code_draw(d, pos, saved);
        } else {
                ui_clear();
        ui_center(20, "MEGAGENESIS V0.2", 2, 0xFFFFD040);
        ui_center(60, "ESCRIBE EL CODIGO DEL HOST", 1, 0xFFFFFFFF);
        for (i = 0; i < 10; i++) {
            char c[2] = { (char)('0' + d[i]), 0 };
            int x = 24 + i * 20 + (i >= 3 ? 8 : 0) + (i >= 6 ? 8 : 0);     /* grupos 3-3-4 */
            ui_text(x, 100, c, 2, i == pos ? 0xFFFFFF40 : 0xFFFFFFFF);
            if (i == pos) ui_text(x, 118, "-", 2, 0xFFFFFF40);
        }
        snprintf(line, sizeof line, "DIGITO %d DE 10", pos + 1);
        ui_center(140, line, 1, 0xFFC0C0FF);
        if (saved) ui_center(154, "ULTIMO CODIGO USADO (START: CONECTAR)", 1, 0xFF80FF80);
        ui_center(170, "ARRIBA/ABAJO: CAMBIAR   IZQ/DER: MOVER", 1, 0xFF8080A0);
        ui_center(184, "START: CONECTAR    O: CANCELAR", 1, 0xFF8080A0);
}
                present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Modos                                                               */
/* ------------------------------------------------------------------ */
static void net_close(void)
{
    if (g_net >= 0) { closesocket(g_net); g_net = -1; }
    g_rxlen = 0;
}





/* v1.8: COPIAS de run_host_inner / run_host / run_client para el modo de 4. El 1vs1 de arriba no se toca. */
/* v1.8: COPIA de run_online() para el modo de 4: carga el nucleo con 4 mandos (Four Score) y corre session_loop4 */
static int run_online4(int is_host, int D)
{
    int ok;
    for (;;) {
        if (g_one) {                                  /* v0.2: 1 vs 1 = mismos 2 mandos normales que SOLO */
            if (!core_load()) { net_close(); return 0; }
        } else {
            g_four = 1;
            if (!core_load4()) { g_four = 0; net_close(); return 0; }
        }
        ok = session_loop(is_host ? 0 : 1, D, g_maxframes);
        core_unload();
        g_four = 0;
        if (!g_sw_pending) break;
        /* v0.3.9: cambio de juego: marca de fin, ROM nueva y otra sesion con el mismo delay (sin repetir el handshake) */
        g_sw_pending = 0;
        if (!game_switch_apply()) { ok = 0; break; }
    }
    net_close();
    return ok;
}

static int run_host4_inner(void)
{
    uint32_t ip = 0;
    char code[20], l2[48], l3[48];
    int lfd, D = 0, got_ip = 0, mism = 0;
    uint32_t col3;
    Upnp up;

    net_ensure();
    memset(&up, 0, sizeof up);
    if (g_cfg.upnp) {
        g_stage = "upnp";
        ui_show("CREANDO SALA...", "ABRIENDO EL PUERTO (UPNP)", NULL);
        upnp_open(g_cfg.port, &up);
        if (!g_running) return 1;
    } else {
        logf_("upnp: apagado (upnp=off en config.txt)");
    }
    g_stage = "buscando-ip";
    ui_show("CREANDO SALA...", "BUSCANDO TU IP PUBLICA", NULL);
    if (g_cfg.public_ip[0] && parse_ip(g_cfg.public_ip, &ip)) { got_ip = 1; logf_("IP publica fijada a mano (public_ip=)"); }
    else if (get_public_ip(&ip)) got_ip = 1;
    else logf_("ipify: no pude obtener la IP publica");
    if (!got_ip && up.public_ip && !ip_privada(up.public_ip)) {
        ip = up.public_ip; got_ip = 1;
        logf_("uso la IP WAN que dio el router por UPnP");
    }
    if (!got_ip) { g_err = "NO PUDE OBTENER TU IP PUBLICA"; return 0; }
    if (up.public_ip && up.public_ip != ip) {
        mism = 1;
        logf_("AVISO: la IP del router (%u.%u.%u.%u) es distinta de la que ve internet (%u.%u.%u.%u): "
              "probable CGNAT o doble NAT, desde afuera no se llega al puerto", IP4(up.public_ip), IP4(ip));
    }
    code_encode(ip, g_cfg.port, code);
    logf_("sala %s creada: ip=%u.%u.%u.%u puerto=%d codigo=%s", g_one ? "1 vs 1" : "2 vs 2", IP4(ip), g_cfg.port, code);

    lfd = tcp_listen(g_cfg.port);
    if (lfd < 0) { g_err = "NO PUDE ABRIR EL PUERTO"; return 0; }

    snprintf(l2, sizeof l2, "PUERTO TCP %d", g_cfg.port);
    col3 = 0xFFFFC040;
    if (!g_cfg.upnp)                                   snprintf(l3, sizeof l3, "UPNP APAGADO: ABRE EL PUERTO");
    else if (!up.router)                               snprintf(l3, sizeof l3, "SIN UPNP: ABRE EL PUERTO A MANO");
    else if (up.public_ip && ip_privada(up.public_ip)) snprintf(l3, sizeof l3, "ROUTER SIN IP PUBLICA (CGNAT)");
    else if (mism)                                     snprintf(l3, sizeof l3, "ROUTER E INTERNET: IP DISTINTA");
    else if (up.opened)                              { snprintf(l3, sizeof l3, "UPNP: PUERTO ABIERTO"); col3 = 0xFF80FF80; }
    else                                               snprintf(l3, sizeof l3, "UPNP RECHAZADO: ABRE EL PUERTO");
    logf_("estado en pantalla: %s", l3);
    g_stage = "esperando-amigo";
    for (;;) {
        uint16_t e;
        pump();
        if (!g_running) { closesocket(lfd); return 1; }
        e = ui_edges();
        if (e & UI_CANCEL) { closesocket(lfd); g_err = ""; return 1; }
        if (!g_one && (e & UI_TRI)) { g_adapter = (g_adapter + 1) % 3; logf_("adaptador elegido: %s", adapter_names[g_adapter]); }
if (hr_usable()) {
            hr_host_draw(code, l2, l3, col3, g_one);
        } else {
                ui_clear();
        ui_center(20, "MEGAGENESIS V0.2", 2, 0xFFFFD040);
        ui_center(64, g_one ? "SALA 1 VS 1 - TU CODIGO:" : "SALA 2 VS 2 - TU CODIGO:", 1, 0xFFFFFFFF);
        { char pc[24]; code_pretty(code, pc); ui_center(84, pc, 2, 0xFFFFFF40); }
        ui_center(116, "DASELO A TU AMIGO", 1, 0xFFC0C0FF);
        ui_center(136, l2, 1, 0xFFC0C0FF);
        ui_center(154, l3, 1, col3);
        ui_center(176, "ESPERANDO AL AMIGO...", 1, 0xFFFFFFFF);
        if (!g_one) { char ad[64]; snprintf(ad, sizeof ad, "ADAPTADOR (TRIANGULO): %s", adapter_names[g_adapter]); ui_center(188, ad, 1, 0xFFC0FFC0); }
        ui_center(204, "O: CANCELAR", 1, 0xFF8080A0);
}
                present();
        {
            int r = fd_wait(lfd, POLLIN, 0);
            if (r > 0) {
                struct sockaddr_in pa;
                socklen_t pl = sizeof pa;
                int c;
                memset(&pa, 0, sizeof pa);
                c = accept(lfd, (struct sockaddr *)&pa, &pl);
                if (c >= 0) {
                    uint32_t pip = ntohl(pa.sin_addr.s_addr);
                    logf_("conexion entrante de %u.%u.%u.%u", IP4(pip));
                    g_net = c; sock_nodelay(c); break;
                }
                logf_("accept fallo (errno=%d)", errno);
            }
#ifdef NESNET_HOST
            sleep_ms(16);
#endif
        }
    }
    closesocket(lfd);
    ui_show("AMIGO CONECTADO", "MIDIENDO LATENCIA...", NULL);
    if (!handshake_host4(&D)) { net_close(); return 0; }
    return run_online4(1, D);
}

static int run_host4(void)
{
    int ok = run_host4_inner();
    upnp_close();
    return ok;
}

static int run_client4(void)
{
    char code[20];
    uint32_t ip;
    int port, D = 0;

    if (g_cfg.code[0]) snprintf(code, sizeof code, "%s", g_cfg.code);
    else if (!ui_enter_code(code)) { g_err = ""; return 1; }

    if (!code_decode(code, &ip, &port)) { logf_("codigo escrito=%s: INVALIDO", code); g_err = "CODIGO INVALIDO"; return 0; }
    logf_("codigo escrito=%s -> destino %u.%u.%u.%u:%d", code, IP4(ip), port);
    net_ensure();
    g_stage = "conectando";
    {
        char l2[48];
        snprintf(l2, sizeof l2, "%u.%u.%u.%u:%d", IP4(ip), port);
        ui_show("CONECTANDO...", l2, NULL);
    }
    g_net = tcp_connect(ip, port, 10000);
    if (g_net < 0) {
        g_err = g_conn_kind == 1 ? "SIN RESPUESTA DEL HOST (10 S)" : "EL HOST RECHAZO LA CONEXION";
        return 0;
    }
    logf_("connect OK en %u ms", (unsigned)g_conn_ms);
    ui_show("CONECTADO", "SINCRONIZANDO...", NULL);
    if (!handshake_client4(&D)) { net_close(); return 0; }
    return run_online4(0, D);
}

static int run_solo(void)
{
    if (!core_load()) return 0;
    sram_begin();                         /* v1.9: carga el guardado de bateria (si el juego lo usa) */
    session_loop(-1, 0, g_maxframes);
    sram_save(0);                         /* v1.9: guarda al salir (si cambio) */
    g_sram_on = 0;
    core_unload();
    return 1;
}

/* ------------------------------------------------------------------ */
/* Programa                                                            */
/* ------------------------------------------------------------------ */
static int g_prepared;
static void app_prepare(const char *argv0)
{
    if (g_prepared) return;
    g_prepared = 1;
    if (argv0) {
        const char *s = strrchr(argv0, '/');
        if (s && s > argv0) {
            size_t n = (size_t)(s - argv0);
            if (n < sizeof g_dir) { memcpy(g_dir, argv0, n); g_dir[n] = 0; }
        }
    }
    {
        char p[300], q[300];
        snprintf(p, sizeof p, "%s/silversky.log", g_dir);
        snprintf(q, sizeof q, "%s/silversky.old.log", g_dir);
        remove(q);
        rename(p, q);                     /* conserva el log de la vez anterior */
        g_log = fopen(p, "w");
    }
    logf_("MegaGenesis v0.2 (Genesis Plus GX: Mega Drive, Master System y Game Gear; 1 vs 1 y 4 jugadores)");
    cfg_load();
    logf_("config: res=%d render=%s zoom=%d audio=%s", g_cfg.res, g_cfg.render ? "cpu" : "gpu", g_cfg.zoom, g_cfg.audio ? "on" : "off");
    opts_load();                          /* v1.8.2: pantalla y mandos guardados en opciones.txt */
}

static int app_main(const char *argv0)
{
    int choice = -1, from_cfg;

    app_prepare(argv0);

    /* v1.7: arranca en stand-by, sin ROM. La ROM se elige en el menu (ELEGIR ROM) antes de crear/unirse/jugar */
    logf_("stand-by: sin ROM elegida (roms en %s/roms)", g_dir);

    core_boot();

    /* v1.9: si hay una ultima ROM recordada y el archivo sigue en la carpeta, queda ya elegida (el juego sigue sin arrancar) */
    if (g_last_rom[0]) {
        int i, found = -1;
        roms_scan();
        for (i = 0; i < g_nroms; i++) if (!strcmp(g_roms[i].name, g_last_rom)) found = i;
        if (found >= 0 && rom_load(found)) { logf_("ultima ROM recordada y cargada: %s", g_rom_name); g_menu_sel = 1; }
        else logf_("la ultima ROM recordada (%s) ya no esta o no se pudo leer: stand-by", g_last_rom);
    }

    from_cfg = g_cfg.mode[0] != 0;
    if (from_cfg) { logf_("config.txt trae mode=%s: se ignora, primero hay que elegir ROM en el menu", g_cfg.mode); from_cfg = 0; }
    while (g_running) {
        int ok = 1;
        if (choice < 0) choice = ui_menu();
        if (choice < 0) break;
        if (choice == MODE_ROM) {
            if (ui_rom_select(0)) g_menu_sel = 2;          /* tras elegir, el cursor pasa a CREAR SALA */
            choice = -1;
            continue;
        }
        if (choice == MODE_OPT) {                         /* v1.8.2: OPCIONES (pantalla y mandos) no necesita ROM */
            ui_options();
            choice = -1;
            continue;
        }
        if (!g_rom) { choice = -1; continue; }             /* seguridad: sin ROM no se arranca nada */
        logf_("modo elegido: %s", choice == MODE_SOLO ? "SOLO (2 mandos)" : choice == MODE_HOST1 ? "CREAR SALA 1 VS 1 (host, mando 1)" :
              choice == MODE_JOIN1 ? "UNIRSE 1 VS 1 (mando 2)" : choice == MODE_HOST ? "CREAR SALA 2 VS 2 (host, mandos 1-2)" : "UNIRSE 2 VS 2 (mandos 3-4)");
        g_err = "";
        if (choice == MODE_SOLO) ok = run_solo();
        else if (choice == MODE_HOST1 || choice == MODE_JOIN1) {      /* v0.2: 1 vs 1 (protocolo propio; el 2 vs 2 no se toca) */
            g_one = 1; g_proto = PROTO_VER2;
            ok = choice == MODE_HOST1 ? run_host4() : run_client4();
            g_one = 0; g_proto = PROTO_VER4;
        }
        else if (choice == MODE_HOST) ok = run_host4();
        else ok = run_client4();
        choice = -1;
#ifdef NESNET_HOST
        if (g_maxframes && !g_ui_has_script) g_running = 0;   /* pruebas: una sola sesion (con guion, sigue hasta que se agote) */
#endif
        if (!ok || g_err[0]) {
            logf_("fin con error: %s", g_err);
            if (g_err[0]) ui_message(g_err, "X: VOLVER AL MENU", 600);
        }
    }
    logf_("salida");
    au_close();
    retro_deinit();
    if (g_log) fclose(g_log);
    return 0;
}

#ifdef NESNET_PS3
int main(int argc, const char *argv[])
{
    app_prepare(argc > 0 ? argv[0] : NULL);
    ioPadInit(7);
    /* Modo seguro sin tocar archivos: mantener L1 al arrancar = forzar 720p; R1 = render por CPU */
    {
        int i;
        for (i = 0; i < 25; i++) {            /* ~0,5 s para que el mando responda */
            padData *d = pad_read(0);
            if (d->BTN_L1) { g_cfg.res = 720; }
            if (d->BTN_R1) { g_cfg.render = 1; }
            if (d->BTN_R2) { g_cfg.audio = 0; }
            usleep(20000);
        }
        if (g_cfg.res || g_cfg.render) logf_("config final: res=%d render=%s", g_cfg.res, g_cfg.render ? "cpu" : "gpu");
    }
    platform_init();
    au_open();
    return app_main(argc > 0 ? argv[0] : NULL);
}
#endif

#ifdef NESNET_HOST
/* Pruebas en PC:
 *   silversky_test ROM local   FRAMES            -> sin retraso, 2 jugadores simulados
 *   silversky_test ROM ref     FRAMES D          -> referencia local con retraso D
 *   silversky_test ROM host    FRAMES PUERTO [D] -> host de red
 *   silversky_test ROM client  FRAMES PUERTO     -> cliente de red (127.0.0.1)
 *   nesnet_test --ui DIR                      -> vuelca pantallas de la interfaz en PPM
 */
static void dump_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    int i;
    if (!f) return;
    if (g_hr_on) {
        fprintf(f, "P6\n%d %d\n255\n", HR_W, HR_H);
        for (i = 0; i < HR_W * HR_H; i++) {
            uint8_t px[3] = { (uint8_t)(g_hr[i] >> 16), (uint8_t)(g_hr[i] >> 8), (uint8_t)g_hr[i] };
            fwrite(px, 1, 3, f);
        }
        fclose(f);
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", SCR_W, SCR_H);
    for (i = 0; i < SCR_W * SCR_H; i++) {
        uint8_t px[3] = { (uint8_t)(g_fb[i] >> 16), (uint8_t)(g_fb[i] >> 8), (uint8_t)g_fb[i] };
        fwrite(px, 1, 3, f);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    const char *mode;
    uint32_t frames;
    int D = 6, port = 7777, ok = 1;

    if (argc >= 3 && !strcmp(argv[1], "--hr")) {
        /* prueba v0.3.0: dibuja una pantalla de muestra y vuelca g_hr (argv[2] = carpeta) */
        static uint8_t dummy[4];
        int d9[10] = { 1, 9, 0, 2, 4, 5, 3, 1, 8, 7 }, kinds[5] = { MK_CONT, MK_SAVE, MK_LOAD, MK_RESET, MK_EXIT }, ex[STATE_SLOTS] = { 1, 0, 1, 0, 0, 0 }, i, x, y;
        const char *names[] = { "options", "code", "host", "menu4", "solo", "solo_c1", "solo_c2", "show", "solo_n", "menu_norom", "menu_rom" };
        g_rom = dummy; snprintf(g_rom_name, sizeof g_rom_name, "Mega Man X.sfc");
        for (y = 0; y < SCR_H; y++) for (x = 0; x < SCR_W; x++) g_fb_save[y * SCR_W + x] = 0xFF000000u | ((uint32_t)(40 + y / 2) << 16) | ((uint32_t)(90 + x / 3) << 8) | (uint32_t)(200 - y / 3) | (((x / 16 + y / 16) & 1) ? 0x202020u : 0);
        if (!hr_prepare()) { printf("hr_prepare fallo\n"); return 2; }
        g_screen = 1; g_volume = 80; g_netinfo = 1; g_state_slot = 2;
        for (i = 0; i < 11; i++) {
            char path[400];
            FILE *f;
            int k;
            switch (i) {
            case 0: hr_opt_draw(1); break;
            case 1: hr_code_draw(d9, 4, 0); break;
            case 2: hr_host_draw("1902453187", "PUERTO TCP 7777", "UPNP: PUERTO ABIERTO", 0xFF80FF80u, 1); break;
            case 3: hr_menu4_draw(1); break;
            case 4: hr_alt_build(); hr_solo_draw(kinds, 5, 1, -1, 0, NULL, ex); break;
            case 5: hr_alt_build(); hr_solo_draw(kinds, 5, 3, MK_RESET, 1, NULL, ex); break;
            case 6: hr_alt_build(); hr_solo_draw(kinds, 5, 2, MK_LOAD, 1, NULL, ex); break;
            case 7: hr_show_draw("CONECTANDO...", "190.245.31.87:7777", NULL); break;
            case 8: hr_alt_build(); hr_solo_draw(kinds, 3, 2, -1, 1, NULL, ex); break;
            case 9: g_rom = NULL; hr_menu_draw(3, 0, ""); g_rom = dummy; break;
            default: hr_menu_draw(1, 1, g_rom_name); break;
            }
            snprintf(path, sizeof path, "%s/hr_%s.ppm", argv[2], names[i]);
            f = fopen(path, "wb");
            if (!f) return 2;
            fprintf(f, "P6\n%d %d\n255\n", HR_W, HR_H);
            for (k = 0; k < HR_W * HR_H; k++) { uint8_t px[3] = { (uint8_t)(g_hr[k] >> 16), (uint8_t)(g_hr[k] >> 8), (uint8_t)g_hr[k] }; fwrite(px, 1, 3, f); }
            fclose(f);
        }
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "--ui")) {
        char p[300];
        static const char *items[3] = { "SOLO - 2 MANDOS", "CREAR SALA 2 VS 2 (HOST)", "UNIRSE A SALA 2 VS 2" };
        int i;
        ui_clear();
        ui_center(20, "MEGAGENESIS V0.2", 2, 0xFFFFD040);
        ui_center(46, "SEGA CON NETPLAY PARA PS3", 1, 0xFFC0C0FF);
        for (i = 0; i < 3; i++) {
            char line[40];
            snprintf(line, sizeof line, "%s %s", i == 0 ? ">" : " ", items[i]);
            ui_center(90 + i * 22, line, 1, i == 0 ? 0xFFFFFFFF : 0xFF8080A0);
        }
        snprintf(p, sizeof p, "%s/menu.ppm", argv[2]); dump_ppm(p);
        {
            char code[20];
            code_encode(((uint32_t)181 << 24) | (45u << 16) | (200u << 8) | 17u, 7777, code);
            ui_clear();
            ui_center(20, "MEGAGENESIS V0.2", 2, 0xFFFFD040);
            ui_center(64, "TU CODIGO DE SALA:", 1, 0xFFFFFFFF);
            { char pc[24]; code_pretty(code, pc); ui_center(84, pc, 2, 0xFFFFFF40); }
            ui_center(116, "DASELO A TU AMIGO", 1, 0xFFC0C0FF);
            ui_center(136, "PUERTO 7777", 1, 0xFFC0C0FF);
            ui_center(170, "ESPERANDO AL AMIGO...", 1, 0xFFFFFFFF);
            ui_center(200, "O: CANCELAR", 1, 0xFF8080A0);
            snprintf(p, sizeof p, "%s/host.ppm", argv[2]); dump_ppm(p);
        }
        return 0;
    }

    if (argc < 4) { fprintf(stderr, "uso: %s ROM modo FRAMES [...]\n", argv[0]); return 2; }
    mode = argv[2];
    frames = (uint32_t)atoi(argv[3]);
    if (argc > 4) port = atoi(argv[4]);
    g_maxframes = frames;
    if (getenv("NESNET_UI")) { g_ui_script = getenv("NESNET_UI"); g_ui_has_script = 1; }   /* pruebas del menu de salir */
    if (getenv("NESNET_R2")) g_exit_at = (uint32_t)atoi(getenv("NESNET_R2"));
    if (getenv("NESNET_R2B")) g_exit_at2 = (uint32_t)atoi(getenv("NESNET_R2B"));
    if (getenv("NESNET_SHOTF")) {                                                /* prueba v0.3.5: cuadros con L2 */
        const char *q = getenv("NESNET_SHOTF");
        int k = 0;
        while (*q && k < 8) { g_shot_at[k++] = (uint32_t)atoi(q); while (*q && *q != ',') q++; if (*q == ',') q++; }
    }
    if (getenv("NESNET_NETINFO")) g_netinfo = atoi(getenv("NESNET_NETINFO"));   /* prueba: modo de info de red */
    if (getenv("NESNET_NOSKIP")) sk_on = 0;                                     /* prueba v0.2.5: sin salto de dibujo */
    if (getenv("NESNET_FAKEDRAW_MS")) g_fake_draw_us = (unsigned long long)atoi(getenv("NESNET_FAKEDRAW_MS")) * 1000ULL;
    if (getenv("NESNET_RESET_REF")) {                                            /* prueba v1.9.1: reinicios de la referencia "a" o "a,b" */
        const char *rr = getenv("NESNET_RESET_REF");
        g_ref_reset[0] = (uint32_t)atoi(rr);
        if (strchr(rr, ',')) g_ref_reset[1] = (uint32_t)atoi(strchr(rr, ',') + 1);
    }
    signal(SIGPIPE, SIG_IGN);
    if (!strcmp(mode, "app")) {
        /* flujo real: lee DIR/config.txt y ejecuta app_main (argv[4] = carpeta) */
        char exe[300];
        int rc;
        snprintf(exe, sizeof exe, "%s/EBOOT.BIN", argv[4]);
        if (getenv("NESNET_UI")) { g_ui_script = getenv("NESNET_UI"); g_ui_has_script = 1; }
        if (getenv("NESNET_R2")) g_exit_at = (uint32_t)atoi(getenv("NESNET_R2"));
        rc = app_main(exe);
        printf("RESULT mode=app frames=%u hash=%08X desyncs=%d rc=%d\n", (unsigned)g_frames_done,
               (unsigned)g_run_hash, g_desyncs, rc);
        return rc;
    }
    snprintf(g_cfg.rom, sizeof g_cfg.rom, "%s", argv[1]);
    g_cfg.port = port;
    if (!read_whole_file(argv[1], &g_rom, &g_romsz)) { fprintf(stderr, "no puedo leer la ROM\n"); return 2; }
    g_romcrc = crc32_buf(g_rom, g_romsz);
    g_adapter = getenv("NESNET_ADAPTER") ? atoi(getenv("NESNET_ADAPTER")) : sega_adapter_default(g_rom, g_romsz);   /* prueba */
    if (getenv("NESNET_ONE")) { g_one = 1; g_proto = PROTO_VER2; }                                                     /* prueba: 1 vs 1 */
    snprintf(g_dir, sizeof g_dir, "/tmp");
    core_boot();

    if (!strcmp(mode, "local")) {
        core_load(); session_loop(-1, 0, frames); core_unload();
    } else if (!strcmp(mode, "sticktest")) {
        /* v1.8.1: prueba de la palanca: recorre los 256 valores de cada eje y comprueba direcciones y zona muerta */
        unsigned v, bad = 0;
        for (v = 0; v < 256; v++) {
            uint16_t h = stick_nes_bits(v, 128), w = stick_nes_bits(128, v);
            int exp = v < 78 ? -1 : v > 178 ? 1 : 0;
            if (h != (exp < 0 ? NB_LEFT : exp > 0 ? NB_RIGHT : 0)) bad++;
            if (w != (exp < 0 ? NB_UP : exp > 0 ? NB_DOWN : 0)) bad++;
        }
        if (stick_nes_bits(0, 0) != (NB_LEFT | NB_UP) || stick_nes_bits(255, 255) != (NB_RIGHT | NB_DOWN) ||
            stick_nes_bits(255, 0) != (NB_RIGHT | NB_UP) || stick_nes_bits(0, 255) != (NB_LEFT | NB_DOWN) ||
            stick_nes_bits(128, 128) != 0 || stick_nes_bits(120, 140) != 0) bad++;
        printf("sticktest bad=%u (centro 128, zona muerta 78..178)\n", bad);
        return bad != 0;
    } else if (!strcmp(mode, "screentest")) {
        /* v1.8.2: pruebas del escalado de pantalla (canvas_blit_cpu, la misma funcion que usa la PS3) */
        static const int dims[4][3] = { { 1280, 720, 3 }, { 1920, 1080, 3 }, { 1920, 1080, 4 }, { 720, 480, 2 } };
        unsigned bad = 0;
        int di, md;
        static uint32_t fbuf[SCR_W * SCR_H], buf[1920 * 1080], ref[1920 * 1080];
        int x, y;
        for (y = 0; y < SCR_H; y++) for (x = 0; x < SCR_W; x++) fbuf[y * SCR_W + x] = 0xFF000000u | ((uint32_t)y << 8) | (uint32_t)x;
        for (di = 0; di < 4; di++) {
            int dw = dims[di][0], dh = dims[di][1], z = dims[di][2];
            for (md = 0; md < 3; md++) {
                int oh = SCR_H * z, ow = screen_out_w(md, dw, oh, z);
                int ox = (dw - ow) / 2, oy = (dh - oh) / 2, errs = 0, dx, dy;
                unsigned fc = 0;
                size_t i;
                for (i = 0; i < (size_t)dw * dh; i++) buf[i] = 0xDEADBEEFu;     /* basura previa: lo de fuera de la imagen debe quedar en 0 */
                canvas_blit_cpu(buf, dw, dh, md, z, fbuf, &fc);
                for (dy = 0; dy < dh; dy++)
                    for (dx = 0; dx < dw; dx++) {
                        uint32_t got = buf[(size_t)dy * dw + dx], want = 0;
                        if (dy >= oy && dy < oy + oh && dx >= ox && dx < ox + ow)
                            want = fbuf[((dy - oy) / z) * SCR_W + ((dx - ox) * SCR_W / ow)];
                        if (got != want) errs++;
                    }
                /* modo 0: identico, byte a byte, al escalado de la v1.8.1 (cada pixel repetido z veces) */
                if (md == 0) {
                    for (i = 0; i < (size_t)dw * dh; i++) ref[i] = 0;
                    for (dy = 0; dy < oh; dy++)
                        for (dx = 0; dx < SCR_W * z; dx++)
                            ref[(size_t)(oy + dy) * dw + ox + dx] = fbuf[(dy / z) * SCR_W + dx / z];
                    if (memcmp(buf, ref, (size_t)dw * dh * 4)) errs++;
                }
                /* repeticion de columnas en la primera fila: original a 720p = todas x3; 4:3 = 192 de x4 y 64 de x3; 16:9 = todas x5 */
                if (dw == 1280 && dh == 720) {
                    int run = 1, n3 = 0, n4 = 0, n5 = 0, nx = 0, row = oy * dw + ox;
                    for (dx = 1; dx <= ow; dx++) {
                        if (dx < ow && buf[row + dx] == buf[row + dx - 1]) { run++; continue; }
                        if (run == 3) n3++; else if (run == 4) n4++; else if (run == 5) n5++; else nx++;
                        run = 1;
                    }
                    if (md == 0 && !(ow == 768 && n3 == 256 && !n4 && !n5 && !nx)) errs++;
                    if (md == 1 && !(ow == 960 && n4 == 192 && n3 == 64 && !n5 && !nx)) errs++;
                    if (md == 2 && !(ow == 1280 && n5 == 256 && !n3 && !n4 && !nx)) errs++;
                }
                printf("screentest %dx%d z=%d modo=%d: imagen %dx%d en (%d,%d) errores=%d\n", dw, dh, z, md, ow, oh, ox, oy, errs);
                bad += (unsigned)errs;
            }
        }
        /* cambiar de modo no deja residuo: 16:9 durante 8 cuadros y luego original; a los 4 cuadros los bordes quedan limpios */
        {
            int dw = 1280, dh = 720, z = 3, k, dx, dy, errs = 0;
            unsigned fc = 0;
            size_t i;
            for (i = 0; i < (size_t)dw * dh; i++) buf[i] = 0;
            for (k = 0; k < 8; k++) canvas_blit_cpu(buf, dw, dh, 2, z, fbuf, &fc);
            for (k = 0; k < 4; k++) canvas_blit_cpu(buf, dw, dh, 0, z, fbuf, &fc);
            for (dy = 0; dy < dh; dy++)
                for (dx = 0; dx < dw; dx++)
                    if ((dx < 256 || dx >= 1024) && buf[(size_t)dy * dw + dx] != 0) errs++;
            printf("screentest cambio 16:9 -> original: residuos=%d\n", errs);
            bad += (unsigned)errs;
        }
        /* v0.3.7: con el fondo armado, lo de fuera de la imagen (1280x720) es el cielo del menu; en otras medidas sigue negro */
        {
            int dw = 1280, dh = 720, z = 3, dx, dy, errs = 0;
            unsigned fc = 0;
            size_t i;
            (void)hr_prepare();
            for (md = 0; md < 3; md++) {
                int oh = SCR_H * z, ow = screen_out_w(md, dw, oh, z), ox = (dw - ow) / 2, oy = (dh - oh) / 2;
                for (i = 0; i < (size_t)dw * dh; i++) buf[i] = 0xDEADBEEFu;
                fc = 0;
                canvas_blit_cpu(buf, dw, dh, md, z, fbuf, &fc);
                for (dy = 0; dy < dh; dy++)
                    for (dx = 0; dx < dw; dx++) {
                        uint32_t got = buf[(size_t)dy * dw + dx], want = g_hr_sky[(size_t)dy * HR_W + dx];
                        if (!(dy >= oy && dy < oy + oh && dx >= ox && dx < ox + ow) && got != want) errs++;
                    }
                printf("screentest fondo en barras modo=%d: listo=%d errores=%d\n", md, g_hr_ready, errs);
            }
            bad += (unsigned)errs;
            {   /* 1920x1080 sigue en negro (el fondo es de 1280x720) */
                int dw2 = 1920, dh2 = 1080, e2 = 0;
                for (i = 0; i < (size_t)dw2 * dh2; i++) buf[i] = 0xDEADBEEFu;
                fc = 0;
                canvas_blit_cpu(buf, dw2, dh2, 0, 3, fbuf, &fc);
                for (dy = 0; dy < dh2; dy++) for (dx = 0; dx < 100; dx++) if (buf[(size_t)dy * dw2 + dx] != 0) e2++;
                printf("screentest 1080p barras negras errores=%d\n", e2);
                bad += (unsigned)e2;
            }
        }
        /* costo relativo en CPU (solo orientativo, en PC) */
        {
            int dw = 1280, dh = 720, z = 3, k;
            unsigned fc = 0;
            uint32_t t0;
            for (md = 0; md < 3; md++) {
                t0 = now_ms();
                for (k = 0; k < 600; k++) canvas_blit_cpu(buf, dw, dh, md, z, fbuf, &fc);
                printf("screentest tiempo modo %d: %u ms por 600 cuadros (PC)\n", md, (unsigned)(now_ms() - t0));
            }
        }
        printf("screentest TOTAL bad=%u\n", bad);
        return bad != 0;
    } else if (!strcmp(mode, "ref4")) {
        /* v1.8: referencia de 4 jugadores locales con el mismo retraso D */
        D = argc > 4 ? atoi(argv[4]) : 6;
        g_four = 1;
        core_load4(); session_loop(-2, D, frames); core_unload();
        g_four = 0;
    } else if (!strcmp(mode, "host4")) {
        int lfd = tcp_listen(port);
        if (lfd < 0) { fprintf(stderr, "no puedo escuchar\n"); return 2; }
        if (argc > 5) g_cfg.delay = atoi(argv[5]);
        g_net = accept(lfd, NULL, NULL);
        closesocket(lfd);
        sock_nodelay(g_net);
        ok = handshake_host4(&D);
        if (ok) ok = run_online4(1, D);
        if (!ok) fprintf(stderr, "ERROR: %s\n", g_err);
    } else if (!strcmp(mode, "client4")) {
        int tries;
        for (tries = 0; tries < 50 && g_net < 0; tries++) {
            g_net = tcp_connect(0x7F000001u, port, 2000);
            if (g_net < 0) sleep_ms(100);
        }
        if (g_net < 0) { fprintf(stderr, "no pude conectar\n"); return 2; }
        ok = handshake_client4(&D);
        if (ok) ok = run_online4(0, D);
        if (!ok) fprintf(stderr, "ERROR: %s\n", g_err);
    } else if (!strcmp(mode, "codetest")) {
        /* v1.9.1: codigo de 10 digitos (solo la IP); el puerto sale de config.txt */
        char c[20], pc[24]; uint32_t ip; int p, n = 0, bad = 0;
        uint32_t t;
        g_cfg.port = 7777;
        for (t = 0; t < 200000; t++) {
            uint32_t a = t * 2654435761u;
            code_encode(a ? a : 1, 7777, c);
            if (strlen(c) != 10 || !code_decode(c, &ip, &p) || ip != (a ? a : 1) || p != 7777) bad++;
            code_pretty(c, pc);
            if (strlen(pc) != 12 || !code_decode(pc, &ip, &p) || ip != (a ? a : 1)) bad++;      /* con espacios tambien */
            n++;
        }
        code_encode(0xB92DC811u, 7777, c);                                  /* 185.45.200.17 */
        if (strcmp(c, "3106785297")) { bad++; printf("codetest muestra: %s\n", c); }
        code_encode(0x01020304u, 7777, c);
        if (strcmp(c, "0016909060")) { bad++; printf("codetest muestra2: %s\n", c); }
        if (code_decode("12345", &ip, &p) || code_decode("12345678901", &ip, &p) || code_decode("4294967296", &ip, &p) ||
            code_decode("0000000000", &ip, &p) || code_decode("123456789012345", &ip, &p)) { bad++; printf("codetest: acepto un codigo malo\n"); }
        printf("codetest n=%d bad=%d\n", n, bad);
        return bad != 0;
    } else if (!strcmp(mode, "statetest")) {
        /* v1.9.1: guardar y cargar estado. Tras cargar, los siguientes cuadros deben dar exactamente los mismos CRC de video. */
        static uint32_t ca[300], cb[300], cc[300];
        uint32_t f;
        size_t n;
        uint8_t *buf;
        unsigned bad = 0;
        core_load();
        n = retro_serialize_size();
        printf("statetest: el nucleo pide %u bytes de estado\n", (unsigned)n);
        for (f = 0; f < 300; f++) step_frame(script_input(0, f), script_input(1, f));
        buf = (uint8_t *)malloc(n);
        if (!buf || !retro_serialize(buf, n)) { printf("statetest: no pude serializar\n"); return 1; }
        for (f = 300; f < 600; f++) { step_frame(script_input(0, f), script_input(1, f)); ca[f - 300] = g_frame_crc; }
        if (!retro_unserialize(buf, n)) { printf("statetest: no pude cargar\n"); return 1; }
        for (f = 300; f < 600; f++) { step_frame(script_input(0, f), script_input(1, f)); cb[f - 300] = g_frame_crc; }
        for (f = 0; f < 300; f++) if (ca[f] != cb[f]) bad++;
        printf("statetest memoria: cuadros distintos tras cargar = %u\n", bad);
        /* por archivo: guardar en la ranura 2, seguir, cargar, repetir */
        retro_unserialize(buf, n);
        free(buf);
        mkdir("/tmp/nn_state_test", 0777);
        snprintf(g_dir, sizeof g_dir, "/tmp/nn_state_test");
        if (!state_save(1)) { printf("statetest: no pude guardar archivo\n"); return 1; }
        for (f = 300; f < 600; f++) { step_frame(script_input(0, f), script_input(1, f)); ca[f - 300] = g_frame_crc; }
        if (state_load(1) != 1) { printf("statetest: no pude cargar archivo\n"); return 1; }
        for (f = 300; f < 600; f++) { step_frame(script_input(0, f), script_input(1, f)); cc[f - 300] = g_frame_crc; }
        {
            unsigned bad2 = 0;
            for (f = 0; f < 300; f++) if (ca[f] != cc[f]) bad2++;
            printf("statetest archivo: cuadros distintos tras cargar = %u\n", bad2);
            bad += bad2;
        }
        printf("statetest existe(ranura 2)=%d existe(ranura 1)=%d\n", state_exists(1), state_exists(0));
        core_unload();
        return bad != 0;
    }
    printf("RESULT mode=%s frames=%u hash=%08X desyncs=%d D=%d first_desync=%d\n", mode,
           (unsigned)g_frames_done, (unsigned)g_run_hash, g_desyncs, D,
           g_first_desync == NO_FRAME ? -1 : (int)g_first_desync);
    return ok ? 0 : 1;
}
#endif
