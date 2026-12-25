/*
 * sound.c
 * 効果音を鳴らす
 *
 * 呼ぶ側は rogue_sound("player_hit") のように「出来事の名前」だけを渡す。
 * 名前とファイルの対応は、exe と同じ場所の sound.cfg に書く。
 *
 *     player_hit = player_hit.wav
 *     gold       = 金貨.wav, 70        （70 は音の大きさ・%）
 *
 * sound.cfg に書いていない名前や、読めない wav は、鳴らないだけで
 * ゲームはそのまま続く。理由を見たいときは sound.cfg に log = on と書くと
 * sound_log.txt に残る。
 *
 * PlaySound は同時に 1 つしか鳴らせず、「自分が当てた」直後の「敵の反撃」が
 * 前の音を消してしまう。そのため waveOut で複数の音を重ねて鳴らす。
 */

#include <stdbool.h>

#include "sound.h"

#if defined(HAVE_WINDOWS_H)

# include <windows.h>
# include <mmsystem.h>
# include <stdint.h>
# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# define MAX_SOUNDS 64    /* sound.cfg に書ける音の数 */
# define MAX_CHANNELS 8   /* 同時に鳴らせる音の数 */
# define SOUND_GAP 120    /* 続けて起きた出来事の音をずらす間隔（ミリ秒） */
# define MAX_LEAD 360     /* これより先まで予約が詰まったら鳴らさない */
# define PATH_LEN 1024
# define MAX_WAV_SIZE (32 * 1024 * 1024)

/* 読み込んだ音 1 つ分。data は 16bit の波形 */
typedef struct {
	char name[32];
	int16_t *data;
	size_t samples; /* 左右を別に数えた個数 */
	WORD channels;
	DWORD rate;
} sound_entry;

/* 音を出す口 1 つ分 */
typedef struct {
	HWAVEOUT device;
	WAVEHDR header;
	WORD channels;
	DWORD rate;
	bool playing;
} sound_channel;

static sound_entry sounds[MAX_SOUNDS];
static int sound_count = 0;
static sound_channel channel[MAX_CHANNELS];
static ULONGLONG next_start = 0;
static int master_volume = 100;
static bool log_enabled = false;
static wchar_t base_dir[PATH_LEN]; /* exe のあるフォルダ（末尾に \ が付く） */

/* sound_log: 鳴らした・鳴らせなかった理由を sound_log.txt に書く */
static void
sound_log(const char *name, const char *result)
{
	wchar_t path[PATH_LEN + 32];
	FILE *fp;

	if (!log_enabled) {
		return;
	}
	swprintf(path, PATH_LEN + 32, L"%lssound_log.txt", base_dir);
	if ((fp = _wfopen(path, L"ab"))) {
		fprintf(fp, "%s\t%s\r\n", name, result);
		fclose(fp);
	}
}

static uint32_t
read_le(const unsigned char *p, int bytes)
{
	uint32_t v = 0;

	while (bytes--) {
		v = (v << 8) | p[bytes];
	}
	return v;
}

/* to_int16: どの形式の 1 サンプルも 16bit の値に直す */
static int
to_int16(const unsigned char *p, int bits, bool is_float)
{
	if (is_float) {
		float f;

		memcpy(&f, p, sizeof(f));
		if (!(f > -1.0f)) {
			return -32768;
		}
		return (f >= 1.0f) ? 32767 : (int)(f * 32767.0f);
	}
	if (bits == 8) {
		return ((int)p[0] - 128) * 256;
	}
	/* 16・24・32bit は上の 2 バイトだけ使う */
	return (int16_t)read_le(p + bits / 8 - 2, 2);
}

/* parse_wav: wav ファイルの中身から波形を取り出す。失敗したら false */
static bool
parse_wav(const unsigned char *buf, size_t size, int volume, sound_entry *s)
{
	size_t pos = 12, i;
	int tag = 0, bits = 0;

	if (size < 12 || memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4)) {
		return false;
	}
	while (size - pos >= 8) {
		const unsigned char *body = buf + pos + 8;
		size_t left = size - pos - 8;
		size_t len = read_le(buf + pos + 4, 4);

		if (len > left) {
			len = left; /* 途中で切れている wav は有る分だけ使う */
		}
		if (!memcmp(buf + pos, "fmt ", 4) && len >= 16) {
			tag = read_le(body, 2);
			s->channels = (WORD)read_le(body + 2, 2);
			s->rate = read_le(body + 4, 4);
			bits = read_le(body + 14, 2);
			if (tag == 0xFFFE && len >= 26) {
				tag = read_le(body + 24, 2);
			}
		} else if (!memcmp(buf + pos, "data", 4)) {
			int step = bits / 8;
			bool ok = (tag == 1 && (bits == 8 || bits == 16 ||
						   bits == 24 || bits == 32)) ||
				  (tag == 3 && bits == 32);

			if (!ok || s->channels < 1 || s->channels > 2 ||
			    s->rate < 4000 || s->rate > 192000) {
				return false;
			}
			s->samples = len / step;
			s->samples -= s->samples % s->channels;
			if (s->samples == 0 ||
			    !(s->data = malloc(s->samples * 2))) {
				return false;
			}
			for (i = 0; i < s->samples; i++) {
				int v = to_int16(body + i * step, bits,
					    tag == 3) * volume / 100;

				s->data[i] = (int16_t)v;
			}
			return true;
		}
		if (len + (len & 1) > left) {
			break;
		}
		pos += 8 + len + (len & 1);
	}
	return false;
}

/* load_sound: sound フォルダの wav を 1 つ読み込んで表に足す */
static void
load_sound(const char *name, const char *file, int volume)
{
	wchar_t wfile[PATH_LEN], path[PATH_LEN * 2];
	unsigned char *buf = NULL;
	long size;
	FILE *fp;
	sound_entry *s = &sounds[sound_count];
	bool ok = false;

	if (sound_count >= MAX_SOUNDS || strlen(name) >= sizeof(s->name)) {
		sound_log(name, "too many sounds or name too long");
		return;
	}
	/* sound.cfg は UTF-8。W の付く関数を使うので日本語のファイル名も通る */
	if (!MultiByteToWideChar(CP_UTF8, 0, file, -1, wfile, PATH_LEN)) {
		sound_log(name, "bad file name");
		return;
	}
	swprintf(path, PATH_LEN * 2, L"%lssound\\%ls", base_dir, wfile);
	if (!(fp = _wfopen(path, L"rb"))) {
		sound_log(name, "file not found");
		return;
	}
	fseek(fp, 0, SEEK_END);
	size = ftell(fp);
	rewind(fp);
	memset(s, 0, sizeof(*s));
	if (size > 0 && size <= MAX_WAV_SIZE && (buf = malloc(size)) &&
	    fread(buf, 1, size, fp) == (size_t)size) {
		ok = parse_wav(buf, size, volume, s);
	}
	free(buf);
	fclose(fp);
	if (!ok) {
		sound_log(name, "not a supported wav");
		return;
	}
	strcpy(s->name, name);
	sound_count++;
	sound_log(name, "loaded");
}

/* trim: 前後の空白と改行を取る */
static char *
trim(char *s)
{
	char *end;

	while (*s == ' ' || *s == '\t') {
		s++;
	}
	end = s + strlen(s);
	while (end > s && strchr(" \t\r\n", end[-1])) {
		*--end = '\0';
	}
	return s;
}

static int
clamp_volume(int v)
{
	return (v < 0) ? 0 : (v > 100) ? 100 : v;
}

/*
 * init_sound
 * sound.cfg を読み、書いてある音を全部メモリに読み込む（起動時に 1 回）
 */
void
init_sound(void)
{
	wchar_t path[PATH_LEN + 32];
	char line[1024];
	wchar_t *slash;
	DWORD len;
	FILE *fp;

	len = GetModuleFileNameW(NULL, base_dir, PATH_LEN);
	if (len == 0 || len >= PATH_LEN ||
	    !(slash = wcsrchr(base_dir, L'\\'))) {
		return;
	}
	slash[1] = L'\0';

	swprintf(path, PATH_LEN + 32, L"%lssound.cfg", base_dir);
	if (!(fp = _wfopen(path, L"rb"))) {
		return;
	}
	while (fgets(line, sizeof(line), fp)) {
		char *key = line, *value, *comma;
		int volume = 100;

		if (!strncmp(key, "\xEF\xBB\xBF", 3)) {
			key += 3; /* メモ帳などが付ける BOM を飛ばす */
		}
		key = trim(key);
		if (*key == '#' || !(value = strchr(key, '='))) {
			continue;
		}
		*value++ = '\0';
		key = trim(key);
		value = trim(value);
		if (!strcmp(key, "volume")) {
			master_volume = clamp_volume(atoi(value));
			continue;
		}
		if (!strcmp(key, "log")) {
			log_enabled = !strcmp(value, "on");
			continue;
		}
		if ((comma = strrchr(value, ','))) {
			char *number = trim(comma + 1);

			if (*number && strspn(number, "0123456789") ==
					   strlen(number)) {
				volume = clamp_volume(atoi(number));
				*comma = '\0';
				value = trim(value);
			}
		}
		if (*key && *value) {
			load_sound(key, value, volume * master_volume / 100);
		}
	}
	fclose(fp);
}

/* free_channel: 空いている口を 1 つ返す。全部鳴っていれば NULL */
static sound_channel *
free_channel(const sound_entry *s)
{
	sound_channel *empty = NULL;
	int i;

	for (i = 0; i < MAX_CHANNELS; i++) {
		sound_channel *c = &channel[i];

		if (c->playing) {
			if (!(c->header.dwFlags & WHDR_DONE)) {
				continue;
			}
			waveOutUnprepareHeader(c->device, &c->header,
			    sizeof(c->header));
			free(c->header.lpData);
			c->playing = false;
		}
		if (c->device && c->channels == s->channels &&
		    c->rate == s->rate) {
			return c; /* 同じ形式で開いてあればそのまま使える */
		}
		if (!empty) {
			empty = c;
		}
	}
	return empty;
}

static bool
open_channel(sound_channel *c, const sound_entry *s)
{
	WAVEFORMATEX f;

	if (c->device) {
		if (c->channels == s->channels && c->rate == s->rate) {
			return true;
		}
		waveOutClose(c->device);
		c->device = NULL;
	}
	memset(&f, 0, sizeof(f));
	f.wFormatTag = WAVE_FORMAT_PCM;
	f.nChannels = s->channels;
	f.nSamplesPerSec = s->rate;
	f.wBitsPerSample = 16;
	f.nBlockAlign = (WORD)(s->channels * 2);
	f.nAvgBytesPerSec = s->rate * f.nBlockAlign;
	if (waveOutOpen(&c->device, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) !=
	    MMSYSERR_NOERROR) {
		c->device = NULL;
		return false;
	}
	c->channels = s->channels;
	c->rate = s->rate;
	return true;
}

/*
 * play: 音を鳴らす。鳴り終わるのは待たない。
 * 同じ瞬間に続けて呼ばれたら、頭に無音を付けて少しずつずらす。
 */
static const char *
play(const sound_entry *s)
{
	ULONGLONG now = GetTickCount64();
	ULONGLONG lead = (next_start > now) ? next_start - now : 0;
	sound_channel *c;
	size_t silence;
	int16_t *buf;

	if (lead > MAX_LEAD) {
		return "skipped (too many sounds at once)";
	}
	if (!(c = free_channel(s))) {
		return "skipped (all channels busy)";
	}
	if (!open_channel(c, s)) {
		return "cannot open audio device";
	}
	silence = (size_t)(lead * s->rate / 1000) * s->channels;
	if (!(buf = calloc(silence + s->samples, 2))) {
		return "out of memory";
	}
	memcpy(buf + silence, s->data, s->samples * 2);

	memset(&c->header, 0, sizeof(c->header));
	c->header.lpData = (LPSTR)buf;
	c->header.dwBufferLength = (DWORD)((silence + s->samples) * 2);
	if (waveOutPrepareHeader(c->device, &c->header, sizeof(c->header)) !=
	    MMSYSERR_NOERROR) {
		free(buf);
		return "cannot prepare";
	}
	if (waveOutWrite(c->device, &c->header, sizeof(c->header)) !=
	    MMSYSERR_NOERROR) {
		waveOutUnprepareHeader(c->device, &c->header,
		    sizeof(c->header));
		free(buf);
		return "cannot play";
	}
	c->playing = true;
	next_start = now + lead + SOUND_GAP;
	return "played";
}

/*
 * rogue_sound
 * 名前の音を鳴らす。sound.cfg に無い名前なら何もせず false を返す
 */
bool
rogue_sound(const char *name)
{
	int i;

	for (i = 0; i < sound_count; i++) {
		if (!strcmp(sounds[i].name, name)) {
			sound_log(name, play(&sounds[i]));
			return true;
		}
	}
	sound_log(name, "not in sound.cfg");
	return false;
}

#else /* not HAVE_WINDOWS_H */

/* Windows 以外では音を鳴らさない */
void
init_sound(void)
{
}

bool
rogue_sound(const char *name)
{
	(void)name;
	return false;
}

#endif /* HAVE_WINDOWS_H */
