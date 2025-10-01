/*
 * Create the thr2shell commands for reading
 * a ".thrl6p" "patch" for THR-II
 *
 * Copyright (c) 2024 by Martin D. J. Rosenau
 *
 * Provided under GPL v2 license
 *
 * Note: This software comes without any warranty
 *
 * Syntax in thr2shell:
 *    | thr2load file.thrl6p
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Known settings:
 *   known[0+3*n] = path without "data:tone:"; NULL = End of list
 *   known[1+3*n] = Group name; NULL = ignore setting
 *   known[2+3*n] = Parameter name; NULL = setting is current group */
static const char * const known[] = {
    "global:THRPresetParamTempo:", NULL, NULL,
    "THRGroupAmp:@asset:", "Amp", NULL,
    "THRGroupAmp:Bass:", "Amp", "Bass",
    "THRGroupAmp:Drive:", "Amp", "Drive",
    "THRGroupAmp:Master:", "Amp", "Master",
    "THRGroupAmp:Mid:", "Amp", "Mid",
    "THRGroupAmp:Treble:", "Amp", "Treble",
    "THRGroupCab:@asset:", NULL, NULL,
    "THRGroupCab:SpkSimType:", "GuitarProc", "SpkSimType",
    "THRGroupFX1Compressor:@asset:", NULL, NULL,
    "THRGroupFX1Compressor:@enabled:", "GuitarProc", "FX1Enable",
    "THRGroupFX1Compressor:Level:", "FX1", "Level",
    "THRGroupFX1Compressor:Sustain:", "FX1", "Sustain",
    "THRGroupFX2Effect:@asset:", "FX2", NULL,
    "THRGroupFX2Effect:Depth:", "FX2", "Depth",
    "THRGroupFX2Effect:@enabled:", "GuitarProc", "FX2Enable",
    "THRGroupFX2Effect:Feedback:", "FX2", "Feedback",
    "THRGroupFX2Effect:Freq:", "FX2", "Freq",
    "THRGroupFX2Effect:Pre:", "FX2", "Pre",
    "THRGroupFX2Effect:Speed:", "FX2", "Speed",
    "THRGroupFX2Effect:@wetDry:", "GuitarProc", "FX2Mix",
    "THRGroupFX3EffectEcho:@asset:", "FX3", NULL,
    "THRGroupFX3EffectEcho:Bass:", "FX3", "Bass",
    "THRGroupFX3EffectEcho:@enabled:", "GuitarProc", "FX3Enable",
    "THRGroupFX3EffectEcho:Feedback:", "FX3", "Feedback",
    "THRGroupFX3EffectEcho:Time:", "FX3", "Time",
    "THRGroupFX3EffectEcho:Treble:", "FX3", "Treble",
    "THRGroupFX3EffectEcho:@wetDry:", "GuitarProc", "FX3Mix",
    "THRGroupFX4EffectReverb:@asset:", "FX4", NULL,
    "THRGroupFX4EffectReverb:Decay:", "FX4", "Decay",
    "THRGroupFX4EffectReverb:@enabled:", "GuitarProc", "FX4Enable",
    "THRGroupFX4EffectReverb:PreDelay:", "FX4", "PreDelay",
    "THRGroupFX4EffectReverb:Time:", "FX4", "Time",
    "THRGroupFX4EffectReverb:Tone:", "FX4", "Tone",
    "THRGroupFX4EffectReverb:@wetDry:", "GuitarProc", "FX4WetSend",
    "THRGroupGate:@asset:", NULL, NULL,
    "THRGroupGate:Decay:", "GuitarProc", "Decay",
    "THRGroupGate:@enabled:", "GuitarProc", "GateEnable",
    "THRGroupGate:Thresh:", "GuitarProc", "Thresh",
    NULL
};

/* Structure holding settings */
typedef struct _t_settings {
    struct _t_settings * next;
    int idx; /* Index into known[] or
              * (-1) = Name of unknown setting
              * (-2) = name of this patch */
    char text[1];
} settingsStruc;

/* Get one character of a file, removing
 * spaces and quotation marks */
static int getourch(FILE *f)
{
    int c;
    do {
       c = fgetc(f);
    } while(((c > 0) && (c <= ' ')) || (c == '\"'));
    return c;
}

/* Append a "settingsStruc" structure to the settings */
static void appendSetting(settingsStruc ** list,
    int idx, const char * text)
{
    while(*list)
    {
        list = &((*list)->next);
    }
    *list = malloc(sizeof(settingsStruc) + strlen(text));
    if(*list)
    {
        (*list)->idx = idx;
        strcpy((*list)->text, text);
    }
}

/* The main program */
int main(int argc, char ** argv)
{
    FILE * f;
    char a[1000], v[100];
    int lens[20];
    int c, l, vl, lvl;
    settingsStruc * settings = NULL, * curset;

    /* Command line check */    
    if(argc != 2)
    {
        fputs("Syntax: Run this from thr2shell:\n"
            "  | thr2load file.thrl6p\n", stderr);
        return 1;
    }
    
    /* Open the input file */
    f = fopen(argv[1], "r");
    if(!f)
    {
        
    }
    
    /* The first character must be '{' */
    if(getourch(f) != '{')
    {
        fclose(f);
        fputs("Error: The file does not start with \'{\'\n", stderr);
        return 3;
    }

    /* Read the file */
    for(lens[0] = lvl = l = 0; lvl >= 0; )
    {
        /* Read the name */
        do {
            c = getourch(f);
            if(l + 1 < sizeof(a))
            {
                a[l++] = c;
            }
        } while((c > 0) && (c != ':'));
        if(c < 0)
        {
            fputs("Error: Unexpected end of the file\n", stderr);
            return 3;
        }
        /* Read the value */
        c = getourch(f);
        if(c == '{')
        {
            if(lvl < 18)
            {
                lens[++lvl] = l;
            }
            continue;
        }
        a[l] = 0;
        v[0] = c;
        vl = 1;
        do {
            c = getourch(f);
            if(vl + 1 < sizeof(v))
            {
                v[vl++] = c;
            }
        } while((c > 0) && (c != '}') && (c != ','));
        if(c < 0)
        {
            fputs("Error: Unexpected end of the file\n", stderr);
            return 3;
        }
        while(c == '}')
        {
            lvl--;
            c = getourch(f);
        }
        l = lens[lvl];
        v[vl - 1] = 0;
        /* Remember the settings... */
        if(!strcasecmp(a, "data:meta:name:"))
        {
            appendSetting(&settings, -2, v);
        }
        else if(!strncasecmp(a, "data:tone:", 10))
        {
            for(c = 0; known[c]; c += 3)
            {
                if(!strcmp(known[c], &(a[10])))
                {
                    break;
                }
            }
            if(known[c] == NULL)
            {
                for(c = 0; known[c]; c += 3)
                {
                    if(!strcasecmp(known[c], &(a[10])))
                    {
                        break;
                    }
                }
            }
            if(known[c] == NULL)
            {
                appendSetting(&settings, -1, &(a[10]));
            }
            else if(known[c + 1])
            {
                appendSetting(&settings, c, v);
            }
        }
    }

    /* Expecting the end of the file; close the file */
    c = getourch(f);
    fclose(f);
    if((c >= 0) || (lvl < (-1)))
    {
        fputs("Error: Junk at the end of the file\n", stderr);
        return 3;
    }
    
    /* Print the setting name */
    for(curset = settings; curset; curset = curset->next)
    {
        if(curset->idx == (-2))
        {
            printf("echo Loading \"%s\"...\n", curset->text);
            break;
        }
    }
    
    /* Print warning messages */
    for(curset = settings; curset; curset = curset->next)
    {
        if(curset->idx == (-1))
        {
            printf("echo Warning: Setting \"%s\" is unknown.\n", curset->text);
        }
    }
    
    /* Print the "current group" settings */
    for(curset = settings; curset; curset = curset->next)
    {
        if(curset->idx >= 0)
        {
            if(known[curset->idx + 2] == NULL)
            {
                printf("setgroup %s %s\n",
                    known[curset->idx + 1], curset->text);
            }
        }
    }

    /* Print the parameter settings */
    for(curset = settings; curset; curset = curset->next)
    {
        if(curset->idx >= 0)
        {
            if(known[curset->idx + 2])
            {
                printf("setparam %s %s %s\n",
                    known[curset->idx + 2],
                    known[curset->idx + 1], curset->text);
            }
        }
    }
    
    return 0;
}

