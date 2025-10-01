/*
 * THR-II command line based tool
 *
 * Copyright (c) 2024 by Martin D. J. Rosenau
 *
 * Provided under GPL v2 license
 *
 * Warning: This software has been developed based on
 *          unreliable information; it is not guaranteed
 *          that it does not cause damages to your
 *          hardware or data
 *
 * Syntax:
 *    thr2shell /dev/midiX [-d] [-- command line]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <signal.h>
#include <sys/wait.h>

#define MAXCMDLINE 1000

#define VERSION "1.0.0, March 2024"

/* Strings */
static const char T_LOST[] = "Connection to the MIDI device lost\n";
static const char T_SYNTAX[] = "Syntax error\n";
static const char T_SH[] = "/bin/sh";
static const char T_NOSH[] = "Starting /bin/sh failed.\n";
static const char T_NOMEM[] = "Not enough memory.\n";
static const char T_NOGRP[] = "The group name was not found.\n";
static const char T_NOPARM[] = "The parameter name was not found.\n";
static const char T_NOSET[] = "The setting name was not found.\n";
static const char T_NOTINT[] =
    "System settings must be specified by an integer index.\n";
static const char T_READFAIL[] = "Reading the value failed.\n";

/* Structure holding all data required
 * for receiving data from the amplifier
 * ... but also holding some generic program state */
typedef struct {
    FILE * oh; /* Output handle (stdout or ">") */
    FILE * eh; /* Handle where events shall be printed to
                * or NULL if none */
    unsigned char * response; /* Buffer for the response;
                               * NULL if no response shall be
                               * received */
    unsigned char * symtab; /* The symbol table */
    int ih; /* Input handle (stdin or "|") */
    int mh; /* The MIDI device handle */
    int maxresp; /* Maximum response length */
    int dp; /* Data position */
    int dl; /* Data length */
    int bpp; /* Bytes per packet */
    unsigned char evnt[32]; /* The event received */
    unsigned char hbits; /* The high bits */
    unsigned char st; /* The MIDI Rx parser state */
    unsigned char dt; /* Device type byte */
    unsigned char ds; /* Device subtype byte */
    unsigned char ctr0; /* Tx counter for "pp"=0 */
    unsigned char ctr1; /* Tx counter for "pp"=1 */
    unsigned char inchn; /* "pp" value of current Rx packet */
} rxState;

/* List of know groups that always seem to have
 * the same "current group setting" */
static const char * const noSettingGroups[] = {
    "Tuner", "GuitarProc", "SpkSimSubR",
    "GuitarEQL", "GuitarEQR", "AudioEQL",
    "AudioEQR", "DEQ_L_GT", "DEQ_R_GT",
    "DEQ_L", "DEQ_R", NULL };

/* Forward function declarations */
static int runProgram(rxState * rst, int prompt, char * cmdLine);

/* --------------- */

/* If the program is running on a computer that does not
 * store "float" as IEEE 754 32-bit floating point value
 * (or uses a different byte order for floating point
 * and integer ...) the following two functions must be
 * replacted! */

/* Convert float to an int containing the bits
 * In other words: Get the bit representation of a float */
static inline unsigned floatToInt(float value)
{
    union {
        float f;
        uint32_t u;
    } u;
    u.f = value;
    return u.u;
}

/* Convert an int containing the bits to float
 * In other words: Build a float from the given bit representation */
static inline float intToFloat(unsigned value)
{
    union {
        float f;
        uint32_t u;
    } u;
    u.u = value;
    return u.f;
}

/* --------------- */

/* Make a file close-on-exec */
static inline void makeCloseExec(int file)
{
    fcntl(file, F_SETFD, fcntl(file, F_GETFD) | FD_CLOEXEC);
}

/* Convert little-endian to number */
static inline unsigned getLittle(const unsigned char * value)
{
    return value[0] + 0x100 * value[1] +
        0x10000 * value[2] + 0x1000000 * value[3];
}

/* Convert a number to little-endian */
static inline void setLittle(unsigned value, unsigned char * data)
{
    data[0] = value;
    data[1] = value >> 8;
    data[2] = value >> 16;
    data[3] = value >> 24;
}

/* Print a value from the amplifier followed by a line break */
static void printValue(FILE *fo, unsigned char * val)
{
    unsigned u1, u2;
    u1 = getLittle(val);
    u2 = getLittle(val + 4);
    if(u1 == 2)
    {
        fprintf(fo, "#%u\n", u2);
    }
    else if((u1 == 3) && (u2 == 0))
    {
        fputs("false\n", fo);
    }
    else if((u1 == 3) && (u2 == 1))
    {
        fputs("true\n", fo);
    }
    else if(u1 == 4)
    {
        fprintf(fo, "%f\n", intToFloat(u2));
    }
    else
    {
        fprintf(fo, "<unsupported type: 0x%08X, 0x%08X>\n", u1, u2);
    }
}

/* Print a symbol name */
static void printSymbolName(rxState * rst, FILE * fo, unsigned idx)
{
    unsigned l;
    l = getLittle(rst->symtab + 4);
    if(idx > l)
    {
        fprintf(fo, "<unknown symbol #%u>", idx);
    }
    else
    {
        fwrite(rst->symtab + 12 + 12 * l +
            getLittle(rst->symtab + 12 + 12 * idx),
            1, getLittle(rst->symtab + 20 + 12 * idx), fo);
    }
}

/* Print a symbol name and remove "State" at the end of the name */
static void printSymbolNameNst(rxState * rst, FILE * fo, unsigned idx)
{
    unsigned l, ll;
    l = getLittle(rst->symtab + 4);
    if(idx > l)
    {
        fprintf(fo, "<unknown symbol #%u>", idx);
    }
    else
    {
        ll = getLittle(rst->symtab + 20 + 12 * idx);
        l = 12 + 12 * l + getLittle(rst->symtab + 12 + 12 * idx);
        if(ll > 5)
        {
            if(!memcmp(rst->symtab + l + ll - 5, "State", 5))
            {
                ll -= 5;
            }
        }
        fwrite(rst->symtab + l, 1, ll, fo);
    }
}

/* Find a symbol by name (>= 0) return (-1) if not found */
static int findSymbol(rxState * rst, const char * name)
{
    unsigned l, i, tl;
    l = getLittle(rst->symtab + 4);
    tl = strlen(name);
    for(i = 0; i < l; i++)
    {
        if(getLittle(rst->symtab + 20 + 12 * i) == tl)
        {
            if(!memcmp(rst->symtab + 12 + 12 * l +
                getLittle(rst->symtab + 12 + 12 * i),
                name, tl))
            {
                return i;
            }
        }
    }
    if((name[0] != '\"') || (tl < 3) || (name[tl-1] != '\"'))
    {
        return -1;
    }
    tl -= 2;
    name++;
    for(i = 0; i < l; i++)
    {
        if(getLittle(rst->symtab + 20 + 12 * i) == tl)
        {
            if(!memcmp(rst->symtab + 12 + 12 * l +
                getLittle(rst->symtab + 12 + 12 * i),
                name, tl))
            {
                return i;
            }
        }
    }
    return -1;
}

/* Print an event received */
static void printEvent(rxState * rst)
{
    unsigned grp, prm;
    if((rst->evnt[0] == 4) && (rst->dp == 24))
    {
        grp = getLittle(&(rst->evnt[1]));
        prm = getLittle(&(rst->evnt[5]));
        if(grp == 0xFFFFFFFF)
        {
            fputs("Event: Global setting change, setting=", rst->eh);
        }
        else
        {
            fputs("Event: Parameter change, group=", rst->eh);
            printSymbolName(rst, rst->eh, grp);
            fputs(", parameter=", rst->eh);
        }
        printSymbolName(rst, rst->eh, prm);
        fputs(", value=", rst->eh);
        printValue(rst->eh, &(rst->evnt[9]));
        fflush(rst->eh);
    }
    else if((rst->evnt[0] == 2) && (rst->dp == 24))
    {
        grp = getLittle(&(rst->evnt[5]));
        if(grp == 0xFFFFFFFF)
        {
            fputs("Event: User memory no longer active\n", rst->eh);
        }
        else
        {
            fprintf(rst->eh, "Event: User memory #%u selected\n", grp + 1);
        }
        fflush(rst->eh);
    }
    else if((rst->evnt[0] == 3) && (rst->dp == 16))
    {
        grp = getLittle(&(rst->evnt[1]));
        prm = getLittle(&(rst->evnt[5]));
        fputs("Event: Current group change, group=", rst->eh);
        printSymbolName(rst, rst->eh, grp);
        fputs(", setting=", rst->eh);
        printSymbolName(rst, rst->eh, prm);
        fputc('\n', rst->eh);
        fflush(rst->eh);
    }
}

/* Handle MIDI Rx data
 * Called if poll() detected data or if a blocking read
 * is required; return non-zero if the MIDI connection dropped */
static int processMidiData(rxState * rst)
{
    int i, l;
    unsigned char buffer[1000];
    
    /* Read data */
    l = read(rst->mh, buffer, sizeof(buffer));
    if(l < 1)
    {
        fputs(T_LOST, stderr);
        return 3;
    }
    
    /* Process all data */
    for(i = 0; i < l; i++)
    {
        if(buffer[i] == 0xF0)
        {
            rst->st = 1;
        }
        else if(buffer[i] == 0xF7)
        {
            if(rst->dp >= rst->dl + 8)
            {
                if(rst->evnt[0] == 1)
                {
                    rst->response = 0;
                }
                else if(rst->eh)
                {
                    printEvent(rst);
                }
                rst->dp = 0;
                rst->dl = 0;
            }
            rst->st = 0;
        }
        else if(buffer[i] & 0x80)
        {
            rst->st = 0;
        }
        else if(rst->st < 4)
        {
            if(buffer[i] != "\xF0\0\1\xC"[rst->st++])
            {
                rst->st = 0;
            }
        }
        else if(rst->st < 9)
        {
            rst->st++;
        }
        else if(rst->st == 6)
        {
            if(buffer[i] == 0x4D)
            {
                rst->st++;
            }
            else
            {
                rst->st = 0;
            }
        }
        else if(rst->st == 7)
        {
            rst->st++;
            rst->inchn = buffer[i];
        }
        else if(rst->st == 9)
        {
            rst->st++;
            if(buffer[i] == 0)
            {
                rst->dp = 0;
            }
            else if(rst->dp == 0)
            {
                /* Continuation packet but
                 * we are expecting the first packet */
                rst->st = 0;
            }
        }
        else if(rst->st == 10)
        {
            rst->bpp = 16 * buffer[i];
            rst->st++;
        }
        else if(rst->st == 11)
        {
            rst->bpp += buffer[i] + 1;
            rst->st = 47;
        }
        else if(rst->st == 47)
        {
            rst->hbits = buffer[i];
            rst->st = 40;
        }
        else if((rst->bpp > 0) && (rst->st >= 40))
        {
            rst->bpp--;
            rst->st++;
            rst->hbits <<= 1;
            rst->dp++;
            buffer[i] |= rst->hbits & 0x80;
            if(rst->dp == 1)
            {
                rst->evnt[0] = buffer[i];
                /* Events are only on "pp"=0... */
                if((buffer[i] != 1) && rst->inchn)
                {
                    rst->st = 0;
                }
                else
                {
                    rst->dl = 0;
                }
            }
            else if(rst->dp < 5)
            {
                if(buffer[i])
                {
                    rst->evnt[0] = 0;
                }
            }
            else if(rst->dp < 9)
            {
                rst->dl |= ((int)(buffer[i])) << 8 * (rst->dp - 5);
                if((rst->evnt[0] == 1) && rst->response)
                {
                    rst->response[rst->dp - 5] = buffer[i];
                }
            }
            else if(rst->evnt[0] != 1)
            {
                if(rst->dp < 40)
                {
                    rst->evnt[rst->dp - 8] = buffer[i];
                }
            }
            else if((rst->response) && (rst->dp < rst->maxresp + 9))
            {
                rst->response[rst->dp - 5] = buffer[i];
            }
        }
    }
    return 0;
}

/* Send a command to the amplifier
 * Return non-zero if the MIDI connection dropped
 * Maximum Tx length: 40 bytes
 * response = NULL => Don't wait for a response
 * The response begins with the length word!
 * Maxresponse is maximum length after the length word!*/
static int sendCommand(rxState * rst, unsigned char chn,
    const unsigned char * data, int length,
    unsigned char * response, int maxresponse)
{
    unsigned char buffer[80];
    int i, j;
    
    /* Build the command packet */
    memcpy(buffer, "\xF0\0\1\xC\0\0\x4D\0\0\0", 10);
    buffer[4] = rst->dt;
    buffer[5] = rst->ds;
    buffer[7] = chn;
    if(chn & 1)
    {
        buffer[8] = (rst->ctr1++) & 0x7F;
    }
    else
    {
        buffer[8] = (rst->ctr0++) & 0x7F;
    }
    buffer[10] = (length - 1) / 16;
    buffer[11] = (length - 1) & 15;
    for(i = 0; 7 * i < length; i++)
    {
        buffer[8 * i + 12] = 0;
        for(j = 0; j < 7; j++)
        {
            if(7 * i + j >= length)
            {
                buffer[8 * i + 13 + j] = 0;
            }
            else if(data[7 * i + j] & 0x80)
            {
                buffer[8 * i + 12] |= 0x40 >> j;
                buffer[8 * i + 13 + j] = data[7 * i + j] & ~0x80;
            }
            else
            {
                buffer[8 * i + 13 + j] = data[7 * i + j];
            }
        }
    }
    buffer[8 * i + 12] = 0xF7;
    
    /* Send the command */
    write(rst->mh, buffer, 8 * i + 13);
    
    /* Wait for the response */
    if(response == NULL)
    {
        return 0;
    }
    
    /* Prepare for waiting for the response */
    rst->response = response;
    rst->maxresp = maxresponse;

    /* Wait for the response */
    while(rst->response != NULL)
    {
        i = processMidiData(rst);
        if(i)
        {
            return i;
        }
    }
    return 0;
}

/* Send a command expecting just an error code as response
 * Return > 0 if the connection broke down, 0 on success,
 * errc on error
 * In the cases of errors, error messages are printed. */
static int sendSimpleCommand(rxState * rst, int chn,
    const unsigned char * cmd, int len, int errc)
{
    unsigned char result[16];
    int i;
    i = sendCommand(rst, chn, cmd, len, result, 8);
    if(i < 0)
    {
        return 3;
    }
    if(i)
    {
        return i;
    }
    if((getLittle(result) < 4) || getLittle(&(result[4])))
    {
        fputs("The command failed.\n", rst->oh);
        fflush(rst->oh);
        return errc;
    }
    return 0;
}

/* Handle ">", ">>" and "|"
 * Replace rst->fo and return non-zero on error
 * "dest" is something like "> file", ">> file" or "| command"
 * Simply return 0 if "*dest" is 0. */
static int openOutputFile(rxState * rst, const char * dest)
{
    FILE *f;
    int pip[2];

    /* No "abnormal" destination */
    if(!*dest)
    {
        return 0;
    }
    
    /* Append to file */
    if((dest[0] == '>') && (dest[1] == '>'))
    {
        for(dest += 2; (*dest > 0) && (*dest <= ' '); dest++);
        if(!*dest)
        {
            fputs(T_SYNTAX, stderr);
            return 1;
        }
        f = fopen(dest, "a");
        if(!f)
        {
            fprintf(stderr, "Appending to %s failed.\n", dest);
            return 1;
        }
        rst->oh = f;
        return 0;
    }
    
    /* Write to (new) file */
    if(*dest == '>')
    {
        for(dest++; (*dest > 0) && (*dest <= ' '); dest++);
        if(!*dest)
        {
            fputs(T_SYNTAX, stderr);
            return 1;
        }
        f = fopen(dest, "w");
        if(!f)
        {
            fprintf(stderr, "Writing to %s failed.\n", dest);
            return 1;
        }
        rst->oh = f;
        return 0;
    }
    
    /* To a program? */
    if(*dest != '|')
    {
        fputs(T_SYNTAX, stderr);
        return 1;
    }
    
    /* Start the program! */
    do {
        if(pipe(pip) < 0)
        {
            break;
        }
    } while((pip[0] < 3) || (pip[1] < 3));
    for(dest++; (*dest > 0) && (*dest <= ' '); dest++);
    if(!fork())
    {
        dup2(pip[0], 0);
        close(pip[0]);
        close(pip[1]);
        execlp(T_SH, T_SH, "-c", dest, NULL);
        fputs(T_NOSH, stderr);
        exit(1);
    }
    close(pip[0]);
    makeCloseExec(pip[1]);
    rst->oh = fdopen(pip[1], "w");
    return 0;
}

/* Read the list of settings
 * Return nonzero on connection breakdown.
 * Return (*result) = NULL on read error.
 * The (*result) must be passed to free(). */
static int readSettings(rxState * rst,
    unsigned char ** result,
    const char * buttonArg, int hasButtonArg)
{
    int btn = (-1), len, i;
    unsigned char cmd[12];
    
    *result = NULL;
    
    if(hasButtonArg)
    {
        btn = atoi(buttonArg);
        if(btn < 1)
        {
            fputs("The argument must be a button number.\n", rst->oh);
            return 0;
        }
        btn--;
    }
    
    len = 1000;
    *result = malloc(len + 32);
    
    while(1)
    {
        if(!*result)
        {
            fputs(T_NOMEM, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        memcpy(cmd, "\xC\0\0\0\4\0\0\0", 8);
        setLittle(btn, &(cmd[8]));
        i = sendCommand(rst, 1, cmd, 12, *result, len + 20);
        if(i)
        {
            return i;
        }
        i = getLittle(*result);
        if(i <= 16)
        {
            free(*result);
            *result = NULL;
            fputs("Reading the settings table failed.\n", rst->oh);
            return 0;
        }
        if(i <= len)
        {
            return 0;
        }
        len = i + 100;
        *result = realloc(*result, len + 32);
    }
}

/* Convert a string to a setting value; print an error message
 * and return non-zero on error; assumes that the destination
 * and the string may overlap */
static int settingToBinary(FILE * errF, const char * setting,
    unsigned char * result)
{
    if((*setting | 0x20) == 't')
    {
        memcpy(result, "\3\0\0\0\1\0\0\0", 8);
    }
    else if((*setting | 0x20) == 'f')
    {
        memcpy(result, "\3\0\0\0\0\0\0\0", 8);
    }
    else if(*setting == '#')
    {
        setLittle(atoi(setting + 1), result + 4);
        memcpy(result, "\2\0\0\0", 4);
    }
    else if((*setting == '-') || ((*setting >= '0') && (*setting <= '9')))
    {
        setLittle(floatToInt((float)atof(setting)), result + 4);
        memcpy(result, "\4\0\0\0", 4);
    }
    else
    {
        fputs("Invalid value\n", errF);
        fflush(errF);
        return 1;
    }
    return 0;
}

/* Get the next offset of a setting in the settings list
 * Return 0 at the end of the list
 * The first element is at offset 20 */
static unsigned getNextSettingInList(
    const unsigned char * settings, unsigned p)
{
    unsigned len;
    len = getLittle(settings) + 4;
    
    if((p + 6 >= len) || (p == 0))
    {
        return 0;
    }
    else if(settings[p + 5])
    {
        /* Never seen this... */
        p += 10;
    }
    else switch(settings[p + 4])
    {
        case 0:
            p += 6;
            break;
        case 4:
            if(p + 10 >= len)
            {
                return 0;
            }
            p += 10 + getLittle(settings + p + 6);
            break;
        default:
            /* Unsure if some cases are missing... */
            p += 10;
            break;
    }
    if(p + 6 >= len)
    {
        return 0;
    }
    return p;
}

/* Handle the "cursettings" command */
static void printCurrentSettings(rxState * rst,
    const unsigned char * data)
{
    unsigned n = 0, i, v, lvl, grpst = 0;
    for(i = 20; i; i = getNextSettingInList(data, i))
    {
        /* Start of a section? */
        if((data[i + 3] & 0x80) &&
             (data[i + 4] == 2) && (data[i + 5] == 0))
        {
            if(grpst)
            {
                grpst = 0;
            }
            else
            {
                n = getLittle(data + i + 6);
                lvl = 0;
            }
        }
        /* Metadata section */
        else if(n == 0x50525350)
        {
            v = getLittle(data + i);
            if((v == 0) && (data[i + 4] == 4) && (data[i + 5] == 0))
            {
                fputs("Patch name: ", rst->oh);
                v = strnlen(data + i + 10, getLittle(data + i + 6));
                fwrite(data + i + 10, 1, v, rst->oh);
                fputc('\n', rst->oh);
            }
        }
        /* Data section */
        else if(n == 0x47545254)
        {
            if((data[i + 3] & 0x80) && (lvl > 0) &&
                (data[i + 4] == 0) && (data[i + 5] == 0))
            {
                lvl--;
                for(v = 0; v < lvl; v++)
                {
                    fputs("  ", rst->oh);
                }
                fputs("}\n", rst->oh);
            }
            else if(((data[i + 3] & 0x80) == 0) &&
                (data[i + 4] == 1) && (data[i + 5] == 0))
            {
                for(v = 0; v < lvl; v++)
                {
                    fputs("  ", rst->oh);
                }
                printSymbolNameNst(rst, rst->oh,
                    getLittle(data + i));
                if(data[i + 6])
                {
                    fputs(" = true\n", rst->oh);
                }
                else
                {
                    fputs(" = false\n", rst->oh);
                }
            }
            else if(((data[i + 3] & 0x80) == 0) &&
                (data[i + 4] == 2) && (data[i + 5] == 0))
            {
                for(v = 0; v < lvl; v++)
                {
                    fputs("  ", rst->oh);
                }
                printSymbolNameNst(rst, rst->oh,
                    getLittle(data + i));
                fprintf(rst->oh, " = #%u\n",
                    getLittle(data + i + 6));
            }
            else if(((data[i + 3] & 0x80) == 0) &&
                (data[i + 4] == 3) && (data[i + 5] == 0))
            {
                for(v = 0; v < lvl; v++)
                {
                    fputs("  ", rst->oh);
                }
                printSymbolNameNst(rst, rst->oh,
                    getLittle(data + i));
                fprintf(rst->oh, " = %f\n",
                    intToFloat(getLittle(data + i + 6)));
            }
            else if((data[i + 4] == 7) && (data[i + 5] == 0))
            {
                for(v = 0; v < lvl; v++)
                {
                    fputs("  ", rst->oh);
                }
                if(grpst & 2)
                {
                    grpst &= ~2;
                    fputs("current group setting: ", rst->oh);
                    printSymbolName(rst, rst->oh,
                        getLittle(data + i + 6));
                    fputc('\n', rst->oh);
                }
                else
                {
                    grpst = 7;
                    fputs("group ", rst->oh);
                    printSymbolName(rst, rst->oh,
                        getLittle(data + i + 6));
                    fputs(" {\n", rst->oh);
                    lvl++;
                }
            }
        }
    }
    fflush(rst->oh);
}

/* Handle the "cursave" command */
static void doCursave(rxState * rst,
    const unsigned char * data)
{
    unsigned n = 0, i, v, lvl, grpst = 0, curGroup[5], nsym, lgrp, j;
    nsym = getLittle(rst->symtab + 4);
    for(i = 20; i; i = getNextSettingInList(data, i))
    {
        /* Start of a section? */
        if((data[i + 3] & 0x80) &&
             (data[i + 4] == 2) && (data[i + 5] == 0))
        {
            if(grpst)
            {
                grpst = 0;
            }
            else
            {
                n = getLittle(data + i + 6);
                lvl = 0;
            }
        }
        /* Metadata section */
        else if(n == 0x50525350)
        {
            v = getLittle(data + i);
            if((v == 0) && (data[i + 4] == 4) && (data[i + 5] == 0))
            {
                fputs("# Patch name: ", rst->oh);
                v = strnlen(data + i + 10, getLittle(data + i + 6));
                fwrite(data + i + 10, 1, v, rst->oh);
                fputc('\n', rst->oh);
            }
        }
        /* Data section */
        else if(n == 0x47545254)
        {
            v = getLittle(data + i);
            if((data[i + 3] & 0x80) && (lvl > 0) &&
                (data[i + 4] == 0) && (data[i + 5] == 0))
            {
                lvl--;
            }
            else if((data[i + 4] == 7) && (data[i + 5] == 0))
            {
                if(grpst & 2)
                {
                    grpst &= ~2;
                    v = getLittle(data + i + 6);
                    if((lgrp < nsym) && (v < nsym))
                    {
                        for(j = 0; noSettingGroups[j]; j++)
                        {
                            if(findSymbol(rst, noSettingGroups[j]) == lgrp)
                            {
                                fputs("# ", rst->oh);
                                break;
                            }
                        }
                        fputs("setgroup ", rst->oh);
                        printSymbolName(rst, rst->oh, lgrp);
                        fputc(' ', rst->oh);
                        printSymbolName(rst, rst->oh, v);
                        fputc('\n', rst->oh);
                    }
                }
                else
                {
                    lgrp = getLittle(data + i + 6);
                    if(lvl < 5)
                    {
                        curGroup[lvl] = lgrp;
                    }
                    lvl++;
                    grpst = 7;
                }
            }
            else if((lvl < 1) || (lvl > 5) ||
                (curGroup[lvl - 1] >= nsym) ||
                (data[i + 5] != 0) ||
                (data[i + 3] & 0x80) || (v >= nsym))
            {
                /* Not supported (with exception of
                 * the 0x80 case: never seen) */
            }
            else if(data[i + 4] == 1)
            {
                fputs("setparam ", rst->oh);
                printSymbolName(rst, rst->oh, curGroup[lvl - 1]);
                fputc(' ', rst->oh);
                printSymbolNameNst(rst, rst->oh, v);
                if(data[i + 6])
                {
                    fputs(" true\n", rst->oh);
                }
                else
                {
                    fputs(" false\n", rst->oh);
                }
            }
            else if(data[i + 4] == 2)
            {
                fputs("setparam ", rst->oh);
                printSymbolName(rst, rst->oh, curGroup[lvl - 1]);
                fputc(' ', rst->oh);
                printSymbolNameNst(rst, rst->oh, v);
                fprintf(rst->oh, " #%u\n",
                    getLittle(data + i + 6));
            }
            else if(data[i + 4] == 3)
            {
                fputs("setparam ", rst->oh);
                printSymbolName(rst, rst->oh, curGroup[lvl - 1]);
                fputc(' ', rst->oh);
                printSymbolNameNst(rst, rst->oh, v);
                fprintf(rst->oh, " %f\n",
                    intToFloat(getLittle(data + i + 6)));
            }
        }
    }
    fflush(rst->oh);
}


/* Execute one command line
 * Return negative in the case of "quit" / "exit", 0 if the
 * program shall be continued or a positive error code
 * to be returned by main()
 * "line" is the actual command line; it also points to
 * the buffer used by runProgram() */
static int executeCommand(rxState * rst, char * line)
{
    int pip1[2], pip2[2], i, o, n, op, ofl;
    char * args[6];
    unsigned char * data;
    
    /* Special case: Comment in a script */
    if(*line == '#')
    {
        return 0;
    }
    
    /* Special case: Output and input from another program */
    if(*line == '|')
    {
        for(i = 1; (line[i] > 0) && (line[i] <= ' '); i++);
        if(line[i] == 0)
        {
            fputs(T_SYNTAX, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        do {
            if(pipe(pip1) < 0)
            {
                break;
            }
        } while((pip1[0] < 3) || (pip1[1] < 3));
        pipe(pip2);
        if(!fork())
        {
            dup2(pip1[0], 0);
            dup2(pip2[1], 1);
            close(pip1[0]);
            close(pip1[1]);
            close(pip2[0]);
            close(pip2[1]);
            execlp(T_SH, T_SH, "-c", line + i, NULL);
            fputs(T_NOSH, stderr);
            exit(1);
        }
        close(pip1[0]);
        close(pip2[1]);
        pip1[0] = rst->ih;
        rst->oh = fdopen(pip1[1], "w");
        rst->ih = pip2[0];
        makeCloseExec(pip1[1]);
        makeCloseExec(pip2[0]);
        i = runProgram(rst, 0, line);
        rst->ih = pip1[0];
        close(pip2[0]);
        return i;
    }
    
    /* Find the position of the output file specifier */
    for(ofl = 0; line[ofl] && (line[ofl] != '|') &&
        (line[ofl] != '>'); ofl++);

    /* Move the "destination" part of the line one character
     * back because splitting the line may overwrite the
     * first character! */
    for(o = ofl + strlen(line + ofl); o >= ofl; o--)
    {
        line[o + 1] = line[o];
    }
    ofl++;

    /* Get the command */
    for(i = 0; (i + 1 < ofl) && (line[i] & 0xFF) > ' '; i++);
    line[i] = 0;
    
    /* Commands that ignore arguments or take the
     * complete line as argument */
    if(!strcasecmp(line, "exit"))
    {
        return -1;
    }
    if(!strcasecmp(line, "quit"))
    {
        return -1;
    }
    if((line[0] == '?') || !strcasecmp(line, "help"))
    {
        if(!openOutputFile(rst, line + ofl))
        {
            fputs("Generic line syntax:\n"
                "    command\n"
                "    | command line\n"
                "    command > file\n"
                "    command >> file\n"
                "    command | command line\n"
                "Commands:\n"
                "    ?\n"
                "    about\n"
                "    cursave [button]\n"
                "    cursetbin [button]\n"
                "    cursettings [button]\n"
                "    echo text\n"
                "    eventoff\n"
                "    eventon\n"
                "    exit\n"
                "    fwver\n"
                "    getglobal setting\n"
                "    getgroup group\n"
                "    getparam group parameter\n"
                "    getsystem setting\n"
                "    help\n"
                "    quit\n"
                "    selectmem button\n"
                "    setglobal setting value\n"
                "    setgroup group setting\n"
                "    setparam group parameter value\n"
                "    setsystem setting value\n"
                "    symbindump\n"
                "    symlist\n"
                "    tapbutton milliseconds\n"
                "\"exit\" and \"quit\" exit this program.\n"
                "For all other commands read the manual page.\n"
                "For a list of known settings read the "
                    "document THR-II-Parameters.html.\n", rst->oh);
        }
        return 0;
    }
    if(!strcasecmp(line, "echo"))
    {
        for(o = ofl - 1; (o > i) && ((line[o - 1] & 0xFF) <= ' '); o--);
        while(((line[i] & 0xFF) <= ' ') && (i < o))
        {
            i++;
        }
        if(line[ofl] == 0)
        {
            write(1, line + i, o - i);
            write(1, "\n", 1);
        }
        else if(!openOutputFile(rst, line + ofl))
        {
            fwrite(line + i, 1, o - i, rst->oh);
            fputc('\n', rst->oh);
            fflush(rst->oh);
        }
        return 0;
    }

    /* Split the command line... */
    o = ++i;
    n = 0;
    while((i + 1 < ofl) && (n < 6))
    {
        while((i + 1 < ofl) && ((line[i] & 0xFF) <= ' '))
        {
            i++;
        }
        if(i + 1 >= ofl)
        {
            break;
        }
        args[n++] = line + o;
        while((line[i] & 0xFF) > ' ')
        {
            line[o++] = line[i++];
        }
        line[o++] = 0;
    }
    
    /* Commands that do not take the output file */
    if((n == 0) && !strcasecmp(line, "eventoff"))
    {
        if(rst->eh)
        {
            fclose(rst->eh);
            rst->eh = NULL;
        }
        return 0;
    }

    /* Open the output file - if any */
    if(openOutputFile(rst, line + ofl))
    {
        return 0;
    }
    
    /* Handle non-special commands */
    if((n == 0) && !strcasecmp(line, "about"))
    {
        fputs("THR2shell, version " VERSION "\n"
            "Copyright (c) 2024 by M. Rosenau\n", rst->oh);
        return 0;
    }
    if((n < 2) && !strcasecmp(line, "cursave"))
    {
        i = readSettings(rst, &data, args[0], n);
        if(i)
        {
            return i;
        }
        if(data)
        {
            doCursave(rst, data);
            free(data);
        }
        return 0;
    }
    if((n < 2) && !strcasecmp(line, "cursetbin"))
    {
        i = readSettings(rst, &data, args[0], n);
        if(i)
        {
            return i;
        }
        if(data)
        {
            fwrite(data + 4, 1, getLittle(data), rst->oh);
            free(data);
            fflush(rst->oh);
        }
        return 0;
    }
    if((n < 2) && !strcasecmp(line, "cursettings"))
    {
        i = readSettings(rst, &data, args[0], n);
        if(i)
        {
            return i;
        }
        if(data)
        {
            printCurrentSettings(rst, data);
            free(data);
        }
        return 0;
    }
    if((n == 0) && !strcasecmp(line, "eventon"))
    {
        i = dup(fileno(rst->oh));
        if(i < 0)
        {
            fputs(T_NOMEM, rst->oh);
        }
        else
        {
            makeCloseExec(i);
            if(rst->eh)
            {
                fclose(rst->eh);
            }
            rst->eh = fdopen(i, "w");
        }
        return 0;
    }
    if((n == 0) && !strcasecmp(line, "fwver"))
    {
        memset(line, 0, 8);
        i = sendCommand(rst, 0, "\1\0\0\0\0\0\0\0", 8,
            (unsigned char *)line, 8);
        if(i)
        {
            return i;
        }
        fprintf(rst->oh, "%X.%X.%X", line[7] & 0xFF,
            line[6] & 0xFF, line[5] & 0xFF);
        if((line[4] > ' ') && (line[4] <= '~'))
        {
            fputc(line[4], rst->oh);
        }
        fputc('\n', rst->oh);
        fflush(rst->oh);
        return 0;
    }
    if((n == 1) && !strcasecmp(line, "getglobal"))
    {
        i = findSymbol(rst, args[0]);
        if(i == (-1))
        {
            fputs(T_NOSET, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        sendCommand(rst, 0, "\x9\0\0\0\x8\0\0\0", 8, NULL, 0);
        memset(line, 0xFF, 4);
        setLittle(i, line + 4);
        i = sendCommand(rst, 0, line, 8, line, 20);
        if(i)
        {
            return i;
        }
        if((getLittle(line) < 12) || getLittle(line + 4))
        {
            fputs(T_READFAIL, rst->oh);
        }
        else
        {
            printValue(rst->oh, line + 8);
        }
        fflush(rst->oh);
        return 0;
    }
    if((n == 1) && !strcasecmp(line, "getgroup"))
    {
        i = findSymbol(rst, args[0]);
        if(i == (-1))
        {
            fputs(T_NOGRP, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        sendCommand(rst, 0, "\x7\0\0\0\4\0\0\0", 8, NULL, 0);
        setLittle(i, line);
        i = sendCommand(rst, 0, line, 4, line, 20);
        if(i)
        {
            return i;
        }
        if((getLittle(line) < 8) || getLittle(line + 4))
        {
            fputs(T_READFAIL, rst->oh);
        }
        else
        {
            printSymbolName(rst, rst->oh, getLittle(line + 8));
            fputc('\n', rst->oh);
        }
        fflush(rst->oh);
        return 0;
    }
    if((n == 2) && !strcasecmp(line, "getparam"))
    {
        i = findSymbol(rst, args[0]);
        if(i == (-1))
        {
            fputs(T_NOGRP, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        o = findSymbol(rst, args[1]);
        if(o == (-1))
        {
            fputs(T_NOPARM, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        sendCommand(rst, 0, "\x9\0\0\0\x8\0\0\0", 8, NULL, 0);
        setLittle(i, line);
        setLittle(o, line + 4);
        i = sendCommand(rst, 0, line, 8, line, 20);
        if(i)
        {
            return i;
        }
        if((getLittle(line) < 8) || getLittle(line + 4))
        {
            fputs(T_READFAIL, rst->oh);
        }
        else
        {
            printValue(rst->oh, line + 8);
        }
        fflush(rst->oh);
        return 0;
    }
    if((n == 1) && !strcasecmp(line, "getsystem"))
    {
        if(args[0][0] == '#')
        {
            args[0]++;
        }
        if((args[0][0] < '0') || (args[0][0] > '9'))
        {
            fputs(T_NOTINT, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        sendCommand(rst, 0, "\xD\0\0\0\x4\0\0\0", 8, NULL, 0);
        setLittle(atoi(args[0]), line);
        i = sendCommand(rst, 0, line, 4, line, 20);
        if(i)
        {
            return i;
        }
        if((getLittle(line) < 8) || getLittle(line + 4))
        {
            fputs(T_READFAIL, rst->oh);
        }
        else
        {
            printValue(rst->oh, line + 8);
        }
        fflush(rst->oh);
        return 0;
    }
    if((n == 1) && !strcasecmp(line, "selectmem"))
    {
        i = atoi(args[0]);
        if(i < 1)
        {
            fputs("Not a valid user button number.\n", rst->oh);
            return 0;
        }
        memcpy(line, "\xE\0\0\0\4\0\0\0", 8);
        setLittle(i - 1, &(line[8]));
        return sendSimpleCommand(rst, 1, line, 12, 0);
    }
    if((n == 2) && !strcasecmp(line, "setglobal"))
    {
        i = findSymbol(rst, args[0]);
        if(i == (-1))
        {
            fputs(T_NOSET, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        if(settingToBinary(rst->oh, args[1], line + 8))
        {
            return 0;
        }
        memset(line, 0xFF, 4);
        setLittle(i, line + 4);
        sendCommand(rst, 0, "\xA\0\0\0\x10\0\0\0", 8, NULL, 0);
        return sendSimpleCommand(rst, 0, line, 16, 0);
    }
    if((n == 2) && !strcasecmp(line, "setgroup"))
    {
        i = findSymbol(rst, args[0]);
        if(i == (-1))
        {
            fputs(T_NOGRP, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        o = findSymbol(rst, args[1]);
        if(o == (-1))
        {
            fputs(T_NOSET, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        setLittle(i, line);
        setLittle(o, line + 4);
        sendCommand(rst, 0, "\x8\0\0\0\x8\0\0\0", 8, NULL, 0);
        return sendSimpleCommand(rst, 0, line, 8, 0);
    }
    if((n == 3) && !strcasecmp(line, "setparam"))
    {
        i = findSymbol(rst, args[0]);
        if(i == (-1))
        {
            fputs(T_NOGRP, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        o = findSymbol(rst, args[1]);
        if(o == (-1))
        {
            fputs(T_NOPARM, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        if(settingToBinary(rst->oh, args[2], line + 8))
        {
            return 0;
        }
        setLittle(i, line);
        setLittle(o, line + 4);
        sendCommand(rst, 0, "\xA\0\0\0\x10\0\0\0", 8, NULL, 0);
        return sendSimpleCommand(rst, 0, line, 16, 0);
    }
    if((n == 2) && !strcasecmp(line, "setsystem"))
    {
        if(args[0][0] == '#')
        {
            args[0][0]++;
        }
        if((args[0][0] < '0') || (args[0][0] > '9'))
        {
            fputs(T_NOTINT, rst->oh);
            fflush(rst->oh);
            return 0;
        }
        i = atoi(args[0]);
        if(settingToBinary(rst->oh, args[1], line + 4))
        {
            return 0;
        }
        setLittle(i, line);
        sendCommand(rst, 0, "\xE\0\0\0\xC\0\0\0", 8, NULL, 0);
        return sendSimpleCommand(rst, 0, line, 12, 0);
    }
    if((n == 0) && !strcasecmp(line, "symbindump"))
    {
        fwrite(rst->symtab + 4, 1,
            getLittle(rst->symtab), rst->oh);
        fflush(rst->oh);
        return 0;
    }
    if((n == 0) && !strcasecmp(line, "symlist"))
    {
        n = getLittle(rst->symtab + 4);
        for(i = 0; i < n; i++)
        {
            fprintf(rst->oh, "%u = ", i);
            printSymbolName(rst, rst->oh, i);
            fputc('\n', rst->oh);
        }
        fflush(rst->oh);
        return 0;
    }
    if((n == 1) && !strcasecmp(line, "tapbutton"))
    {
        i = atoi(args[0]);
        if(i < 1)
        {
            fputs("The time must be a positive integer.\n", rst->oh);
            return 0;
        }
        sendCommand(rst, 0, "\xC\0\0\0\xC\0\0\0", 8, NULL, 0);
        memcpy(line, "\3\0\0\0\2\0\0\0", 8);
        setLittle(i, &(line[8]));
        return sendSimpleCommand(rst, 0, line, 12, 0);
    }
    
    /* Unsupported command */
    fputs("Unsupported command or wrong number of arguments.\n"
        "Use ? to get a list of all commands\n", rst->oh);
    fflush(rst->oh);
    return 0;
}

/* Run the program
 * This is called in a nested way if a "| command line" command
 * is executed.
 * Returns the value to returned by main(); if called in a
 * nested way, non-zero is returned if the program shall
 * exit at once.
 * "prompt" is non-zero if a prompt shall be shown.
 * "cmdLine" is a shared buffer for the command line */
static int runProgram(rxState * rst, int prompt, char * cmdLine)
{
    static const char prompt_t[] = "thr2shell> ";
    struct pollfd pfd[2];
    char inBuffer[100];
    int i, l, p;
    FILE * oldOh;
    
    /* Print the prompt the first time */
    if(prompt)
    {
        fputs(prompt_t, rst->oh);
        fflush(rst->oh);
    }
    
    /* Initialization */
    p = 0;
    
    /* The main loop */
    while(1)
    {
        /* Wait for data from MIDI or from the input */
        pfd[0].fd = rst->ih;
        pfd[0].events = POLLIN | POLLHUP;
        pfd[0].revents = 0;
        pfd[1].fd = rst->mh;
        pfd[1].events = POLLIN | POLLHUP;
        pfd[1].revents = 0;
        poll(pfd, 2, -1);
        
        /* Remove child processes that have been terminated */
        while(waitpid(0, NULL, WNOHANG) > 0);
        
        /* Process input data */
        if(pfd[0].revents)
        {
            l = read(rst->ih, inBuffer, sizeof(inBuffer));
            if(l < 1)
            {
                return 0;
            }
            for(i = 0; i < l; i++)
            {
                if((inBuffer[i] == '\n') || (inBuffer[i] == '\r'))
                {
                    if(p == 0)
                    {
                        /* Skip */
                    }
                    else if(p >= MAXCMDLINE)
                    {
                        fputs("Line too long. Sorry.\n", rst->oh);
                        fputs(prompt_t, rst->oh);
                        fflush(rst->oh);
                        p = 0;
                    }
                    else
                    {
                        while((p > 0) && ((cmdLine[p - 1] & 0xFF) <= ' '))
                        {
                            p--;
                        }
                        cmdLine[p] = 0;
                        oldOh = rst->oh;
                        p = executeCommand(rst, cmdLine);
                        if(oldOh != rst->oh)
                        {
                            fclose(rst->oh);
                            rst->oh = oldOh;
                        }
                        if(p < 0)
                        {
                            return 0;
                        }
                        else if(p > 0)
                        {
                            return p;
                        }
                        if(prompt)
                        {
                            fputs(prompt_t, rst->oh);
                            fflush(rst->oh);
                        }
                        p = 0;
                    }
                }
                else if((p <= MAXCMDLINE) &&
                    (((inBuffer[i] & 0xFF) > ' ') || (p > 0)))
                {
                    cmdLine[p++] = inBuffer[i];
                }
            }
        }
        
        /* Process MIDI data */
        if(pfd[1].revents)
        {
            i = processMidiData(rst);
            if(i)
            {
                return i;
            }
        }
    }
}

/* The main program */
int main(int argc, char ** argv)
{
    int i, l, j, k, m, st, pip[2], mpid, cl;
    struct pollfd pfd;
    rxState rst;
    unsigned char buffer[MAXCMDLINE + 10];
    unsigned u;
    
    /* Command line check */
    for(i = j = st = 1; i < argc; i++)
    {
        if((argv[i][0] == '-') && (argv[i][1] == 'd') && !(j & 4))
        {
            st |= 4;
        }
        else if((argv[i][0] == '-') &&
            (argv[i][1] == '-') && (i + 1 < argc))
        {
            cl = i + 1;
            i = argc + 1;
            st |= 8;
        }
        else if((argv[i][0] != '-') && !(j & 2))
        {
            st |= 2;
            l = i;
        }
        else
        {
            st = 0;
        }
    }
    if((st & 3) != 3)
    {
        fputs("Syntax:\n"
            "    thr2shell /dev/midiX [-d] [-- command line]\n\n"
            "-d means: Ignore the device type code (but not "
            "the manufacturer code)\n"
            "-- means: Start a program and take commands from the output of\n"
            "          that program and pass the output of thr2shell to the\n"
            "          input of that program.\n\n"
            "Copyright (c) 2024 by M. Rosenau\n", stderr);
        return 1;
    }
    
    /* Open the MIDI device */
    memset(&rst, 0, sizeof(rst));
    rst.mh = open(argv[l], O_RDWR);
    if(rst.mh < 0)
    {
        fputs("Failed to open the MIDI device.\n", stderr);
        return 2;
    }
    
    /* Perform a dummy poll() to ensure that the
     * USB MIDI driver starts receiving data
     * (The Linux version I am using starts receiving MIDI
     * data when poll() or read() is called the first time.
     * If sending the "get device type" request before
     * performing read() or poll() and the device responds
     * too fast, the response is lost. */
    pfd.fd = rst.mh;
    pfd.events = POLLIN;
    poll(&pfd, 1, 0);
    
    /* Send the "get device type" request */
    write(rst.mh, "\xF0\x7E\x7F\6\1\xF7", 6);
    
    /* Wait for the response */
    for(rst.st = 0; rst.st < 40; )
    {
        l = read(rst.mh, buffer, sizeof(buffer));
        if(l < 0)
        {
            close(rst.mh);
            fputs(T_LOST, stderr);
            return 3;
        }
        for(i = 0; (i < l) && (rst.st < 40); i++)
        {
            if(buffer[i] == 0xF0)
            {
                rst.st = 1;
            }
            else if(buffer[i] == 0xF7)
            {
                if(rst.st < 16)
                {
                    rst.st = 0;
                }
                else if(rst.st == 31)
                {
                    rst.st = 41;
                }
                else
                {
                    rst.st = 40;
                }
            }
            else if(buffer[i] & 0x80)
            {
                rst.st  = 0;
            }
            else if(rst.st < 8)
            {
                if((buffer[i] &
                    ("\0\xFF\0\xFF\xFF\xFF\xFF\xFF"[rst.st])) ==
                    ("x\x7E\0\6\2\0\1\xC"[rst.st]))
                {
                    rst.st++;
                }
                else if(rst.st > 5)
                {
                    rst.st = 31;
                }
                else
                {
                    rst.st = 0;
                }
            }
            else if(rst.st == 8)
            {
                k = buffer[i];
                rst.st++;
            }
            else if(rst.st == 9)
            {
                k += 128 * buffer[i];
                rst.st++;
            }
            else if(rst.st == 10)
            {
                m = buffer[i];
                rst.st++;
            }
            else if(rst.st == 11)
            {
                m += 128 * buffer[i];
                rst.st++;
            }
            else if(rst.st < 20)
            {
                rst.st++;
            }
        }
    }
    
    /* Correct device? */
    if(rst.st != 40)
    {
        close(rst.mh);
        fputs("This MIDI device does not have the "
            "correct manufacturer code.\n", stderr);
        return 4;
    }
    if((((k != 0x22) && (k != 0x24)) || (m > 5)) && !(st & 4))
    {
        close(rst.mh);
        fprintf(stderr, "Unknown device type code %u,%u "
            "(0x%02X %02X %02X %02X).\n"
            "Use the -d option to ignore this.\n",
            k, m, k & 0x7F, k >> 7, m & 0x7F, m >> 7);
        return 4;
    }
    rst.dt = k & 0x7F;
    rst.ds = m & 0x7F;
    
    /* Read the symbol table */
    i = 100;
    rst.symtab = malloc(i + 16);
    while(1)
    {
        if(!rst.symtab)
        {
            close(rst.mh);
            fputs(T_NOMEM, stderr);
            return 3;
        }
        if(sendCommand(&rst, 0,
            "\3\0\0\0\0\0\0\0", 8, rst.symtab, i))
        {
            close(rst.mh);
            return 3;
        }
        if((getLittle(rst.symtab) != getLittle(rst.symtab + 8)) ||
            (8 + 12 * getLittle(rst.symtab + 4) >=
            getLittle(rst.symtab + 8)))
        {
            close(rst.mh);
            free(rst.symtab);
            fputs("The symbol table was not read correctly.\n", stderr);
            return 7;
        }
        if(getLittle(rst.symtab) <= i)
        {
            break;
        }
        i = getLittle(rst.symtab) + 100;
        rst.symtab = realloc(rst.symtab, i + 16);
    }

    /* Check the symbol table: Are all symbols inside the
     * symbol table? */
    i = getLittle(rst.symtab + 4);
    k = getLittle(rst.symtab + 8);
    for(j = 0; j < i; j++)
    {
        if(getLittle(rst.symtab + 12 * j + 12) +
            getLittle(rst.symtab + 12 * j + 20) +
            12 * i + 8 > k)
        {
            close(rst.mh);
            free(rst.symtab);
            fputs("Unsupported symbol table format.\n", stderr);
            return 8;
        }
    }

    /* Calculate the CRC-32 of the symbol table */
    u = 0xFFFFFFFF;
    for(i = 0; i < k; i++)
    {
        u ^= rst.symtab[4 + i];
        for(j = 0; j < 8; j++)
        {
            if(u & 1)
            {
                u = (u >> 1) ^ 0xEDB88320;
            }
            else
            {
                u >>= 1;
            }
        }
    }

    /* Send the "Start MIDI" command */
    sendCommand(&rst, 0, "\4\0\0\0\4\0\0\0", 8, NULL, 0);
    u = ~u;
    setLittle(u, buffer);
    buffer[11] = 0xFF;
    if(sendCommand(&rst, 0, buffer, 4, &(buffer[4]), 8))
    {
        close(rst.mh);
        free(rst.symtab);
        return 3;
    }
    if(buffer[11] | buffer[10] | buffer[9] | buffer[8])
    {
        close(rst.mh);
        free(rst.symtab);
        fputs("Starting the communication to "
            "the amplifier failed.\n", stderr);
        return 8;
    }
    
    /* Reading another program's stdout shall
     * not cause a SIGPIPE at the end ... */
    signal(SIGPIPE, SIG_IGN);
    
    /* Start the program specified by the command line - if any */
    if(!(st & 8))
    {
        rst.oh = stdout;
        rst.ih = 0;
        j = isatty(0);
    }
    else
    {
        do {
            if(pipe(pip) < 0)
            {
                break;
            }
        } while((pip[0] < 3) || (pip[1] < 3));
        rst.oh = fdopen(pip[1], "w");
        i = pip[1];
        m = pip[0];
        pipe(pip);
        rst.ih = pip[0];
        mpid = fork();
        if(!mpid)
        {
            close(rst.mh);
            dup2(pip[1], 1);
            dup2(m, 0);
            close(pip[0]);
            close(pip[1]);
            close(i);
            close(m);
            close(rst.mh);
            execvp(argv[cl], argv + cl);
            fprintf(stderr, "Could not start %s.\n", argv[cl]);
            exit(1);
        }
        close(pip[1]);
        close(m);
        j = 0;
    }
    
    /* Run the program */
    rst.eh = NULL;
    i = runProgram(&rst, j, (char *)&(buffer[0]));

    /* Clean up */    
    close(rst.mh);
    if(rst.eh)
    {
        fclose(rst.eh);
    }
    if(st & 8)
    {
        close(rst.ih);
        fclose(rst.oh);
        waitpid(mpid, NULL, 0);
    }
    free(rst.symtab);
    return i;
}

