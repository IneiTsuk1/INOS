/* System calls for sound: streams that a program plays or records (sound.h).
   Reading, writing and poll work on their descriptors as on others. */
#include "syscall_internal.h"
#include "open_file.h"
#include "heap.h"
#include "perm.h"
#include "sound.h"

#define FORMAT_FIRST 16         /* the size of struct audio_format when it was new */

int64_t sys_audio_open(struct interrupt_frame *f) {
    struct audio_format format;
    int64_t error = copy_struct_from_user(&format, sizeof(format), FORMAT_FIRST, ARG1);
    if (error) return error;
    if (format.direction != AUDIO_PLAY && format.direction != AUDIO_RECORD) return -EINVAL;
    bool record = format.direction == AUDIO_RECORD;
    if (perm_denied(record ? DENY_MICROPHONE : DENY_SOUND)) return -EACCES;
    struct open_file *file = new_file(FILE_AUDIO, record ? O_RDONLY : O_WRONLY);
    if (file == NULL) return -ENOMEM;
    error = sound_open(record, format.rate, format.channels, &file->audio);
    if (error) {
        kfree(file);
        return error;
    }
    int64_t fd = install_file(file, true);
    if (fd < 0) free_file(file);
    return fd;
}

int64_t sys_audio_control(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    if (file->kind != FILE_AUDIO || ARG2 > UINT32_MAX) return -EINVAL;
    return sound_control(file->audio, (uint32_t)ARG2, (int64_t)ARG3, file->flags & O_NONBLOCK);
}

int64_t audio_read(struct open_file *file, uint64_t buffer, uint64_t length) {
    if (length > IO_MAX) length = IO_MAX;
    if (!user_buffer_ok(buffer, length, true)) return -EFAULT;
    void *samples = kmalloc(length ? length : 1);
    if (samples == NULL) return -ENOMEM;
    int64_t n = sound_record(file->audio, samples, length, file->flags & O_NONBLOCK);
    if (n > 0 && !copy_to_user(buffer, samples, (uint64_t)n)) n = -EFAULT;
    kfree(samples);
    return n;
}

int64_t audio_write(struct open_file *file, uint64_t data, uint64_t length) {
    void *samples;
    if (length > IO_MAX) length = IO_MAX;
    int64_t n = copy_in(data, length, &samples);
    if (n) return n;
    n = sound_play(file->audio, samples, length, file->flags & O_NONBLOCK);
    kfree(samples);
    return n;
}
