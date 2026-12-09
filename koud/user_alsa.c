#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <alsa/asoundlib.h>

#define HEADER_LENGTH 14

struct midi_track
{
    off_t track_offset;
    off_t track_end;
    uint64_t curr_tick;
    uint8_t *event;
    size_t event_length;
    uint8_t running_status;
    uint8_t queued;
    uint8_t stopped;
};

int main(int argc, char **argv)
{
    if (argc != 3)
    {
        fprintf(stderr, "usage: %s file.mid hw:CARD,DEVICE,SUBDEVICE\n", argv[0]);
        return 1;
    }
    snd_rawmidi_t *output;
    int result = snd_rawmidi_open(NULL, &output, argv[2], 0);
    if (result < 0)
    {
        fprintf(stderr, "snd_rawmidi_open failed: %s\n", snd_strerror(result));
        return 1;
    }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0)
    {
        perror("open failed");
        snd_rawmidi_close(output);
        return 1;
    }
    uint8_t header[HEADER_LENGTH];
    if (read(fd, header, HEADER_LENGTH) != HEADER_LENGTH)
        return 1;
    if (memcmp(header, "MThd", 4) != 0)
        return 1;
    uint16_t number_of_tracks = (header[10] << 8) | header[11];
    uint16_t ticks_per_beat = (header[12] << 8) | header[13];
    if (!number_of_tracks || !ticks_per_beat || (ticks_per_beat & 0x8000))
        return 1;
    struct midi_track *tracks = calloc(number_of_tracks, sizeof(struct midi_track));
    if (!tracks)
        return 1;
    for (size_t i = 0; i < number_of_tracks; ++i)
    {
        uint8_t track_header[8];
        if (read(fd, track_header, 8) != 8) break;
        if (memcmp(track_header, "MTrk", 4) != 0) break;

        uint32_t track_length = (track_header[4] << 24) | (track_header[5] << 16) | (track_header[6] << 8) | track_header[7];
        tracks[i].track_offset = lseek(fd, 0, SEEK_CUR);
        tracks[i].track_end = tracks[i].track_offset+track_length;
        lseek(fd, track_length, SEEK_CUR);
    }
    uint32_t tempo = 500000;
    uint64_t global_tick = 0;
    int active_tracks = number_of_tracks;
    while (active_tracks > 0)
    {
        size_t min_ind = number_of_tracks;
        for (size_t i = 0; i < number_of_tracks; ++i)
        {
            if (tracks[i].stopped || tracks[i].queued) continue;
            if (tracks[i].track_offset >= tracks[i].track_end)
            {
                tracks[i].stopped = 1;
                active_tracks--;
                continue;
            }
            lseek(fd, tracks[i].track_offset, SEEK_SET);
            uint32_t delta = 0;
            size_t offset = 0;
            uint8_t byte;
            do
            {
                if (read(fd, &byte, 1) != 1)
                {
                    tracks[i].stopped = 1;
                    active_tracks--;
                    break;
                }
                delta = (delta << 7) | (byte & 0x7F);
                offset++;
            }
            while (byte & 0x80);
            if (tracks[i].stopped) continue;
            tracks[i].curr_tick += delta;
            if (read(fd, &byte, 1) != 1)
            {
                tracks[i].stopped = 1;
                active_tracks--;
                continue;
            }
            offset++;
            uint8_t status;
            int running = 0;
            if (byte < 0x80)
            {
                if (!tracks[i].running_status)
                {
                    tracks[i].stopped = 1;
                    active_tracks--;
                    continue;
                }
                status = tracks[i].running_status;
                running = 1;
            }
            else
                status = byte;
            uint32_t length = 0;
            size_t variable_length = 0;
            if (status == 0xFF)
            {
                tracks[i].running_status = 0;
                uint8_t type;
                if (read(fd, &type, 1) != 1) continue;
                offset++;
                do
                {
                    if (read(fd, &byte, 1) != 1) break;
                    length = (length << 7) | (byte & 0x7F);
                    variable_length++;
                }
                while (byte & 0x80);
                offset += variable_length;
                if (type == 0x51 && length == 3)
                {
                    uint8_t data[3];
                    if (read(fd, data, 3) != 3) continue;
                    tempo = (data[0] << 16) | (data[1] << 8) | data[2];
                }
                else if (type == 0x2F)
                {
                    tracks[i].stopped = 1;
                    active_tracks--;
                }
                offset += length;
                tracks[i].track_offset += offset;
                tracks[i].queued = 1;
                tracks[i].event_length = 0;
                continue;
            }
            if (status == 0xF0 || status == 0xF7)
            {
                tracks[i].running_status = 0;
                do
                {
                    if (read(fd, &byte, 1) != 1) break;
                    length = (length << 7) | (byte & 0x7F);
                    variable_length++;
                }
                while (byte & 0x80);
                offset += variable_length;
                tracks[i].event = malloc(length+1);
                if (!tracks[i].event) continue;
                tracks[i].event[0] = status;
                if (read(fd, tracks[i].event+1, length) != (ssize_t)length) continue;
                tracks[i].event_length = length+1;
                offset += length;
                tracks[i].track_offset += offset;
                tracks[i].queued = 1;
                continue;
            }
            int event_length;
            switch (status & 0xF0)
            {
                case 0x80:
                case 0x90:
                case 0xA0:
                case 0xB0:
                case 0xE0:
                    event_length = 3;
                    break;
                case 0xC0:
                case 0xD0:
                    event_length = 2;
                    break;
                default:
                    event_length = 0;
                    break;
            }
            if (!event_length)
            {
                tracks[i].stopped = 1;
                active_tracks--;
                continue;
            }
            tracks[i].running_status = status;
            tracks[i].event = malloc(event_length);
            if (!tracks[i].event) continue;
            tracks[i].event[0] = status;
            if (running)
            {
                tracks[i].event[1] = byte;
                if (event_length == 3)
                {
                    if (read(fd, &tracks[i].event[2], 1) != 1) continue;
                    offset++;
                }
            }
            else
            {
                if (read(fd, tracks[i].event+1, event_length-1) != event_length-1) continue;
                offset += event_length-1;
            }
            tracks[i].event_length = event_length;
            tracks[i].track_offset += offset;
            tracks[i].queued = 1;
        }
        for (size_t i = 0; i < number_of_tracks; ++i)
        {
            if (tracks[i].stopped || !tracks[i].queued) continue;
            if (min_ind == number_of_tracks || tracks[i].curr_tick < tracks[min_ind].curr_tick)
                min_ind = i;
        }
        if (min_ind == number_of_tracks) break;
        if (tracks[min_ind].curr_tick > global_tick)
        {
            uint64_t delta = tracks[min_ind].curr_tick-global_tick;
            uint64_t microseconds = (uint64_t)tempo*delta/ticks_per_beat;
            usleep(microseconds);
            global_tick = tracks[min_ind].curr_tick;
        }
        if (tracks[min_ind].event_length)
        {
            size_t written = 0;
            while (written < tracks[min_ind].event_length)
            {
                ssize_t bytes = snd_rawmidi_write(output, tracks[min_ind].event+written, tracks[min_ind].event_length-written);
                if (bytes < 0)
                {
                    if (bytes == -EINTR) continue;
                    fprintf(stderr, "snd_rawmidi_write failed: %s\n", snd_strerror(bytes));
                    break;
                }
                written += bytes;
            }
        }
        free(tracks[min_ind].event);
        tracks[min_ind].event = NULL;
        tracks[min_ind].event_length = 0;
        tracks[min_ind].queued = 0;
    }
    snd_rawmidi_drain(output);
    for (size_t i = 0; i < number_of_tracks; ++i)
        free(tracks[i].event);
    free(tracks);
    close(fd);
    snd_rawmidi_close(output);

    return 0;
}
