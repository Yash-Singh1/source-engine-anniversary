// The imported MSVCRT ABI is the legacy 32-bit one used by the packaged font libraries.
x86b_gptr crtIob, crtMbCurMax;
struct CrtFile {
    FILE *stream;
    int descriptor;
};
std::unordered_map<x86b_gptr, CrtFile> crtStreams;
std::map<int, uint32_t> crtDescriptors;
std::array<std::recursive_mutex, 64> crtLocks;
std::atomic<uint32_t> crtRandom{1};
constexpr unsigned CrtFileSize = 32;

x86b_gptr crtScratch(x86b_thread *t) {
    auto *thread = static_cast<Thread *>(x86b_thread_user(t));
    if (!thread) return 0;
    if (!thread->crtScratch) thread->crtScratch = heapAlloc(4096, true);
    return thread->crtScratch;
}

uint32_t crtFail(x86b_thread *t, int code, uint32_t value = Invalid) {
    if (const auto scratch = crtScratch(t)) {
        int win = code;
        switch (code) {
        case ENOTEMPTY: win = 41; break;
        case EILSEQ: win = 42; break;
        case ENAMETOOLONG: win = 38; break;
        case ENOSYS: win = 40; break;
        case ERANGE: win = 34; break;
        default: break;
        }
        at<int32_t>(scratch, 0) = win;
    }
    return value;
}

std::filesystem::path crtPath(x86b_gptr input, bool w = false) {
    std::lock_guard lock(loaderLock);
    return hostPath(w ? readW(input) : readA(input));
}

uint32_t crt64(x86b_thread *t, uint64_t result) {
    x86b_set_reg(t, X86B_EDX, result >> 32);
    return result;
}

int openFlags(uint32_t flags) {
    return (flags & 3) | (flags & 8 ? O_APPEND : 0) | (flags & 0x100 ? O_CREAT : 0) |
           (flags & 0x200 ? O_TRUNC : 0) | (flags & 0x400 ? O_EXCL : 0) | O_CLOEXEC;
}

int crtAddFile(int fd) {
    auto object = std::make_shared<Object>(Object::File);
    object->fd = fd;
    int descriptor = 3;
    while (crtDescriptors.contains(descriptor)) ++descriptor;
    crtDescriptors.emplace(descriptor, addObject(std::move(object)));
    return descriptor;
}

uint32_t crtHandle(int descriptor) {
    if (descriptor >= 0 && descriptor < 3) {
        auto &handle = stdHandles[descriptor];
        if (!handle) {
            auto object = std::make_shared<Object>(Object::File);
            object->fd = dup(descriptor);
            if (object->fd >= 0) handle = addObject(std::move(object));
        }
        return handle;
    }
    const auto found = crtDescriptors.find(descriptor);
    return found == crtDescriptors.end() ? 0 : found->second;
}

x86b_gptr crtData(std::string_view dll, std::string_view name) {
    if (dll != "msvcrt.dll") return 0;
    if (name == "__mb_cur_max") {
        if (!crtMbCurMax) crtMbCurMax = allocate(4);
        if (crtMbCurMax) at<uint32_t>(crtMbCurMax, 0) = 1;
        return crtMbCurMax;
    }
    if (name != "_iob") return 0;
    if (!crtIob) {
        crtIob = allocate(CrtFileSize * 3);
        if (!crtIob) return 0;
        std::lock_guard lock(stateLock);
        FILE *const standard[]{stdin, stdout, stderr};
        for (unsigned i = 0; i < 3; ++i) {
            const auto entry = crtIob + i * CrtFileSize;
            crtStreams.emplace(entry, CrtFile{standard[i], int(i)});
            at<uint32_t>(entry, 12) = i == 0 ? 1 : 2;
            at<uint32_t>(entry, 16) = i;
        }
    }
    return crtIob;
}

uint32_t crtDescriptorsApi(x86b_thread *t, const Api &api) {
    const auto name = std::string_view(api.name);
    const auto a = arg(t, 0);
    if (name == "_open" || name == "_wopen" || name == "_sopen") {
        const auto path = crtPath(a, name == "_wopen");
        const auto flags = arg(t, 1);
        const auto mode = !(flags & 0x100) || (arg(t, name == "_sopen" ? 3 : 2) & 0x80) ? 0666 : 0444;
        const int fd = open(path.c_str(), openFlags(flags), mode);
        if (fd < 0) return crtFail(t, errno);
        std::lock_guard lock(objectLock);
        return crtAddFile(fd);
    }
    std::shared_ptr<Object> object;
    {
        std::lock_guard lock(objectLock);
        const auto handle = crtHandle(a);
        object = getObject(handle, Object::File);
        if (object && name == "_get_osfhandle") return handle;
        if (object && name == "_close") {
            objects.erase(handle);
            if (a < 3) stdHandles[a] = 0;
            else crtDescriptors.erase(a);
            return 0;
        }
    }
    if (!object) return name == "_lseeki64" ? (crtFail(t, EBADF), crt64(t, UINT64_MAX)) : crtFail(t, EBADF);
    const auto fd = object->fd;
    if (name == "_dup") {
        const auto copied = dup(fd);
        if (copied < 0) return crtFail(t, errno);
        std::lock_guard lock(objectLock);
        return crtAddFile(copied);
    }
    if (name == "_lseeki64") {
        const auto distance = int64_t(uint64_t(arg(t, 1)) | uint64_t(arg(t, 2)) << 32);
        const auto result = lseek(fd, distance, arg(t, 3));
        if (result < 0) crtFail(t, errno);
        return crt64(t, result);
    }
    if (name == "_locking") {
        const auto mode = arg(t, 1);
        if (mode > 4) return crtFail(t, EINVAL);
        const auto result = lockf(fd, mode ? (mode == 1 || mode == 3 ? F_LOCK : F_TLOCK) : F_ULOCK,
                                  int32_t(arg(t, 2)));
        return result < 0 ? crtFail(t, errno) : 0;
    }
    const auto result = name == "_read" ? read(fd, guest<void>(arg(t, 1)), arg(t, 2))
        : write(fd, guest<void>(arg(t, 1)), arg(t, 2));
    return result < 0 ? crtFail(t, errno) : result;
}

uint32_t crtFind(x86b_thread *t, const Api &api) {
    const auto name = std::string_view(api.name);
    const auto a = arg(t, 0);
    if (name == "_findclose") {
        std::lock_guard lock(objectLock);
        return getObject(a, Object::Search) && objects.erase(a) ? 0 : crtFail(t, EINVAL);
    }
    const auto output = arg(t, 1);
    if (!output) return crtFail(t, EINVAL);
    const auto result = [&](Object &search) {
        const auto &path = search.matches[search.next];
        struct stat data{};
        if (stat(path.c_str(), &data)) return crtFail(t, errno);
        at<uint32_t>(output, 0) = fileAttributes(data) & ~0x80U;
        at<int32_t>(output, 4) = data.st_birthtimespec.tv_sec;
        at<int32_t>(output, 8) = data.st_atimespec.tv_sec;
        at<int32_t>(output, 12) = data.st_mtimespec.tv_sec;
        at<uint32_t>(output, 16) = data.st_size;
        writeString(output + 20, 260, path.filename().string(), false, true);
        return 0U;
    };
    if (name == "_findnext") {
        std::lock_guard lock(objectLock);
        auto search = getObject(a, Object::Search);
        if (!search) return crtFail(t, EINVAL);
        if (search->next + 1 == search->matches.size()) return crtFail(t, ENOENT);
        ++search->next;
        return result(*search);
    }
    const auto path = crtPath(a);
    const auto pattern = path.filename().string();
    auto search = std::make_shared<Object>(Object::Search);
    std::error_code ec;
    for (std::filesystem::directory_iterator it(path.parent_path(), ec), end;
         it != end && !ec; it.increment(ec)) {
        if (pattern == "*.*" || !fnmatch(pattern.c_str(), it->path().filename().c_str(), FNM_CASEFOLD))
            search->matches.push_back(it->path());
    }
    if (search->matches.empty()) return crtFail(t, ENOENT);
    if (const auto status = result(*search)) return status;
    std::lock_guard lock(objectLock);
    return addObject(std::move(search));
}

uint32_t crtPaths(x86b_thread *t, const Api &api) {
    const auto name = std::string_view(api.name);
    const auto a = arg(t, 0);
    if (name == "_getcwd" || name == "_fullpath") {
        std::string path;
        {
            std::lock_guard lock(loaderLock);
            const auto input = name == "_getcwd" ? 0 : arg(t, 1);
            const auto resolved = input ? hostPath(readA(input)) : currentDirectory;
            if (resolved.empty()) return crtFail(t, ENOENT, 0);
            path = windowsPath(resolved);
        }
        const auto size = arg(t, name == "_getcwd" ? 1 : 2);
        if (a && size <= path.size()) return crtFail(t, ERANGE, 0);
        const auto output = a ? a : heapAlloc(std::max<size_t>(size, path.size() + 1));
        if (!output) return crtFail(t, ENOMEM, 0);
        memcpy(guest<void>(output), path.c_str(), path.size() + 1);
        return output;
    }
    const auto path = crtPath(a, name == "_wstat");
    int result = 0;
    if (name == "_access") {
        result = access(path.c_str(), arg(t, 1));
    } else if (name == "rename") {
        result = renamex_np(path.c_str(), crtPath(arg(t, 1)).c_str(), RENAME_EXCL);
    } else if (name == "_mkdir" || name == "_rmdir" || name == "_unlink" || name == "remove") {
        if (name == "_mkdir") result = mkdir(path.c_str(), 0777);
        else if (name == "_rmdir") result = rmdir(path.c_str());
        else result = unlink(path.c_str());
    } else if (name == "_chmod") {
        struct stat data{};
        result = stat(path.c_str(), &data);
        if (!result) result = chmod(path.c_str(), arg(t, 1) & 0x80
            ? data.st_mode | S_IWUSR : data.st_mode & ~(S_IWUSR | S_IWGRP | S_IWOTH));
    } else {
        const auto output = arg(t, 1);
        if (!output) return crtFail(t, EINVAL);
        struct stat value{};
        result = stat(path.c_str(), &value);
        if (result) return crtFail(t, errno);
        const bool size64 = name == "_stati64";
        memset(guest<void>(output), 0, size64 ? 48 : 36);
        const bool directory = S_ISDIR(value.st_mode);
        const auto mode = (directory ? 0x4000 : 0x8000) |
                          ((value.st_mode & S_IRUSR) ? 0x100 : 0) |
                          ((value.st_mode & S_IWUSR) ? 0x80 : 0) | (directory ? 0x40 : 0);
        at<uint16_t>(output, 6) = mode;
        at<int16_t>(output, 8) = 1;
        if (size64) at<int64_t>(output, 24) = directory ? 0 : value.st_size;
        else at<int32_t>(output, 20) = directory ? 0 : value.st_size;
        const unsigned times = size64 ? 32 : 24;
        at<int32_t>(output, times) = value.st_atimespec.tv_sec;
        at<int32_t>(output, times + 4) = value.st_mtimespec.tv_sec;
        at<int32_t>(output, times + 8) = value.st_birthtimespec.tv_sec;
    }
    return result < 0 ? crtFail(t, errno) : 0;
}

uint32_t crtStdio(x86b_thread *t, const Api &api) {
    const auto name = std::string_view(api.name);
    const auto a = arg(t, 0);
    if (name == "fopen" || name == "_wfopen" || name == "_fdopen") {
        const auto mode = name == "_wfopen" ? readW(arg(t, 1)) : readA(arg(t, 1));
        std::shared_ptr<Object> object;
        FILE *file = nullptr;
        int descriptor = -1;
        if (name == "_fdopen") {
            {
                std::lock_guard lock(objectLock);
                object = getObject(crtHandle(a), Object::File);
            }
            if (!object) return crtFail(t, EBADF, 0);
            const auto duplicate = dup(object->fd);
            if (duplicate >= 0) {
                file = fdopen(duplicate, mode.c_str());
                if (!file) close(duplicate);
            }
            descriptor = a;
        } else {
            file = fopen(crtPath(a, name == "_wfopen").c_str(), mode.c_str());
            if (file) {
                const auto duplicate = dup(fileno(file));
                if (duplicate >= 0) {
                    std::lock_guard lock(objectLock);
                    descriptor = crtAddFile(duplicate);
                } else {
                    fclose(file);
                    file = nullptr;
                }
            }
        }
        if (!file) return crtFail(t, errno, 0);
        const auto entry = heapAlloc(CrtFileSize, true);
        if (!entry) { fclose(file); return crtFail(t, ENOMEM, 0); }
        at<int32_t>(entry, 16) = descriptor;
        std::lock_guard lock(stateLock);
        crtStreams.emplace(entry, CrtFile{file, descriptor});
        return entry;
    }
    if (name == "sprintf") {
        const auto text = guestFormat(t, 1);
        memcpy(guest<void>(a), text.c_str(), text.size() + 1);
        return text.size();
    }
    if (name == "printf" || name == "perror") {
        if (name == "printf") {
            const auto text = guestFormat(t, 0);
            return fwrite(text.data(), 1, text.size(), stdout);
        }
        const auto scratch = crtScratch(t);
        const auto code = scratch ? at<int32_t>(scratch, 0) : 0;
        fprintf(stderr, "%s: %s\n", readA(a).c_str(), strerror(code));
        return 0;
    }
    auto pointer = a;
    if (name == "fread" || name == "fwrite") pointer = arg(t, 3);
    if (name == "fputc" || name == "ungetc") pointer = arg(t, 1);
    if (name == "fflush" && !pointer) return fflush(nullptr);
    std::unique_lock lock(stateLock);
    const auto found = crtStreams.find(pointer);
    if (found == crtStreams.end()) return crtFail(t, EBADF);
    const auto [file, descriptor] = found->second;
    if (name == "_fileno") return descriptor;
    if (name == "fclose") {
        crtStreams.erase(found);
        lock.unlock();
        if (descriptor > 2) {
            std::lock_guard objectsGuard(objectLock);
            const auto handle = crtDescriptors.find(descriptor);
            if (handle != crtDescriptors.end()) {
                objects.erase(handle->second);
                crtDescriptors.erase(handle);
            }
        }
        if (descriptor > 2) heapFree(pointer);
        return descriptor < 3 ? fflush(file) : fclose(file);
    }
    lock.unlock();
    if (name == "getc") return getc(file);
    if (name == "feof") return feof(file);
    if (name == "ferror") return ferror(file);
    if (name == "fflush") return fflush(file);
    if (name == "fputc") return fputc(a, file);
    if (name == "ungetc") return ungetc(a, file);
    if (name == "fread") return fread(guest<void>(a), arg(t, 1), arg(t, 2), file);
    if (name == "fwrite") return fwrite(guest<void>(a), arg(t, 1), arg(t, 2), file);
    const auto text = name == "vfprintf" ? guestFormatArgs(readA(arg(t, 1)), [t, i = 0U]() mutable {
        return at<uint32_t>(arg(t, 2), 4 * i++);
    }, false) : guestFormat(t, 1);
    const auto bytes = fwrite(text.data(), 1, text.size(), file);
    return bytes == text.size() ? bytes : crtFail(t, errno);
}

uint32_t crtString(x86b_thread *t, const Api &api) {
    const auto name = std::string_view(api.name);
    const auto a = arg(t, 0);
    const auto b = api.words > 1 ? arg(t, 1) : 0;
    const auto c = api.words > 2 ? arg(t, 2) : 0;
    auto *first = guest<char>(a);
    auto *second = guest<char>(b);
    if (name == "strlen") return strlen(first);
    if (name == "wcslen") return std::char_traits<char16_t>::length(guest<char16_t>(a));
    if (name == "strcmp") return strcmp(first, second);
    if (name == "strncmp") return strncmp(first, second, c);
    if (name == "memcmp") return memcmp(first, second, c);
    if (name == "memchr") return x86b_guest(memchr(first, b, c));
    if (name == "strchr") return x86b_guest(strchr(first, b));
    if (name == "strrchr" || name == "_mbsrchr") return x86b_guest(strrchr(first, b));
    if (name == "strpbrk") return x86b_guest(strpbrk(first, second));
    if (name == "strstr") return x86b_guest(strstr(first, second));
    if (name == "strcpy") strcpy(first, second);
    else if (name == "strncpy") strncpy(first, second, c);
    else if (name == "strcat") strcat(first, second);
    else if (name == "strncat") strncat(first, second, c);
    else if (name == "memmove") memmove(first, second, c);
    else if (name == "memcpy") memcpy(first, second, c);
    else if (name == "memset") memset(first, b, c);
    else if (name == "_strtoi64" || name == "_strtoui64" || name == "strtol" || name == "strtoul") {
        char *end = nullptr;
        errno = 0;
        const auto result = name == "_strtoi64" || name == "strtol" ? uint64_t(strtoll(first, &end, c))
            : strtoull(first, &end, c);
        if (b) at<x86b_gptr>(b, 0) = x86b_guest(end);
        if (name.starts_with("_str")) {
            if (errno) crtFail(t, errno);
            return crt64(t, result);
        }
        if (name == "strtol" && (int64_t(result) > INT32_MAX || int64_t(result) < INT32_MIN)) {
            crtFail(t, ERANGE);
            return int64_t(result) > 0 ? INT32_MAX : INT32_MIN;
        }
        if (name == "strtoul" && result > UINT32_MAX) {
            if (result >= uint64_t(-int64_t(UINT32_MAX)) && first[strspn(first, " \t\n\r\v\f")] == '-')
                return result;
            return crtFail(t, ERANGE);
        }
        if (errno) crtFail(t, errno);
        return result;
    } else if (name == "_ultoa") {
        if (!b || c < 2 || c > 36) return crtFail(t, EINVAL, 0);
        char buffer[33];
        auto *end = buffer + sizeof(buffer);
        *--end = '\0';
        auto number = a;
        do { *--end = "0123456789abcdefghijklmnopqrstuvwxyz"[number % c]; number /= c; } while (number);
        strcpy(second, end);
        return b;
    }
    return a;
}

uint32_t crtFunctions(x86b_thread *t, const Api &api) {
    const auto name = std::string_view(api.name);
    const auto a = api.words > 0 ? arg(t, 0) : 0;
    const auto b = api.words > 1 ? arg(t, 1) : 0;
    if (name == "malloc") return heapAlloc(a);
    if (name == "calloc") return heapAlloc(uint64_t(a) * b, true);
    if (name == "realloc") {
        if (a && !b) { heapFree(a); return 0; }
        return heapRealloc(a, b);
    }
    if (name == "free") { heapFree(a); return 0; }
    if (name == "_strdup") {
        if (!a) return 0;
        const auto bytes = strlen(guest<char>(a)) + 1;
        const auto result = heapAlloc(bytes);
        if (result) memcpy(guest<void>(result), guest<void>(a), bytes);
        return result;
    }
    if (name == "_errno") return crtScratch(t);
    if (name == "_beginthreadex")
        return createGuestThread(arg(t, 2), arg(t, 3), arg(t, 4), arg(t, 5));
    if (name == "_endthreadex") return exitThread(t, api);
    if (name == "_lock" || name == "_unlock") {
        if (a >= crtLocks.size()) return crtFail(t, EINVAL);
        if (name == "_lock") crtLocks[a].lock();
        else crtLocks[a].unlock();
        return 0;
    }
    if (name == "_initterm") {
        for (auto entry = a; entry < b; entry += 4)
            if (const auto fn = at<x86b_gptr>(entry, 0)) call(fn, X86B_CDECL, X86B_RET_NONE, {});
        return 0;
    }
    if (name == "__setusermatherr") return 0;
    if (name == "exit") exitProcess(a);
    if (name == "abort" || name == "_amsg_exit" || name == "_assert") {
        log("guest MSVCRT " + std::string(name) +
            (name == "_assert" ? ": " + readA(a) + " at " + readA(b) + ":" + std::to_string(arg(t, 2)) : ""));
        logGuestStack();
        exitProcess(3);
    }
    if (name == "rand") {
        auto value = crtRandom.load();
        uint32_t next;
        do { next = value * 214013U + 2531011U; } while (!crtRandom.compare_exchange_weak(value, next));
        return (next >> 16) & 0x7fff;
    }
    if (name == "srand") { crtRandom = a; return 0; }
    if (name == "atoi") return atoi(guest<char>(a));
    if (name == "isalpha") return isalpha(uint8_t(a));
    if (name == "isspace") return isspace(uint8_t(a));
    if (name == "isxdigit") return isxdigit(uint8_t(a));
    if (name == "tolower") return int32_t(a) == EOF ? a : tolower(uint8_t(a));
    if (name == "toupper") return int32_t(a) == EOF ? a : toupper(uint8_t(a));
    if (name == "time") {
        const auto now = time(nullptr);
        if (a) at<int32_t>(a, 0) = now <= INT32_MAX ? now : -1;
        return now <= INT32_MAX ? now : Invalid;
    }
    if (name == "gmtime") {
        if (!a) return 0;
        const time_t seconds = at<int32_t>(a, 0);
        tm value{};
        if (!gmtime_r(&seconds, &value)) return 0;
        const auto scratch = crtScratch(t);
        if (!scratch) return 0;
        const auto result = scratch + 16;
        const int32_t fields[]{value.tm_sec, value.tm_min, value.tm_hour, value.tm_mday, value.tm_mon,
                               value.tm_year, value.tm_wday, value.tm_yday, value.tm_isdst};
        memcpy(guest<void>(result), fields, sizeof(fields));
        return result;
    }
    if (name == "atof" || name == "tan" || name == "log10" || name == "_hypot") {
        const auto number = [](uint32_t low, uint32_t high) {
            return std::bit_cast<double>(uint64_t(low) | uint64_t(high) << 32);
        };
        const auto result = name == "atof" ? atof(guest<char>(a)) :
            name == "tan" ? tan(number(a, b)) :
            name == "log10" ? log10(number(a, b)) : hypot(number(a, b), number(arg(t, 2), arg(t, 3)));
        x86b_set_st0(t, result);
        return 0;
    }
    if (name == "mbstowcs" || name == "wcstombs") {
        const auto limit = arg(t, 2);
        if (!b) return crtFail(t, EINVAL);
        if (name == "mbstowcs") {
            const auto text = wide(readA(b));
            if (a && limit) memcpy(guest<void>(a), text.c_str(), std::min<size_t>(limit, text.size() + 1) * 2);
            return a ? std::min<size_t>(limit, text.size()) : text.size();
        }
        const auto text = readW(b);
        if (a && limit) memcpy(guest<void>(a), text.c_str(), std::min<size_t>(limit, text.size() + 1));
        return a ? std::min<size_t>(limit, text.size()) : text.size();
    }
    if (name == "bsearch" || name == "qsort") {
        const bool search = name == "bsearch";
        const auto begin = search ? b : a;
        const auto count = arg(t, search ? 2 : 1), width = arg(t, search ? 3 : 2);
        const auto compare = arg(t, search ? 4 : 3);
        if (!begin || !width || !compare || uint64_t(begin) + uint64_t(width) * count > (1ULL << 32))
            return crtFail(t, EINVAL, 0);
        const auto order = [compare](x86b_gptr left, x86b_gptr right) {
            return int32_t(call(compare, X86B_CDECL, X86B_RET_U32, {left, right}).u32);
        };
        if (search) {
            uint32_t low = 0, high = count;
            while (low < high) {
                const auto middle = low + (high - low) / 2;
                const auto entry = begin + middle * width;
                const auto signedOrder = order(a, entry);
                if (!signedOrder) return entry;
                if (signedOrder < 0) high = middle;
                else low = middle + 1;
            }
        } else {
            std::vector<uint32_t> offsets(count);
            for (uint32_t i = 0; i < count; ++i) offsets[i] = i * width;
            std::sort(offsets.begin(), offsets.end(), [&](auto left, auto right) {
                return order(begin + left, begin + right) < 0;
            });
            std::vector<uint8_t> bytes(size_t(count) * width);
            for (uint32_t i = 0; i < count; ++i)
                memcpy(bytes.data() + size_t(i) * width, guest<void>(begin + offsets[i]), width);
            if (!bytes.empty()) memcpy(guest<void>(begin), bytes.data(), bytes.size());
        }
        return 0;
    }
    const auto scratch = crtScratch(t);
    if (!scratch) return 0;
    if (name == "getenv") {
        auto key = readA(a);
        for (char &ch : key) ch = std::toupper(static_cast<unsigned char>(ch));
        std::lock_guard lock(stateLock);
        const auto found = environment.find(key);
        const auto *value = found == environment.end() ? getenv(key.c_str()) : found->second.c_str();
        if (!value) return 0;
        writeString(scratch + 512, 3584, value, false, true);
        return scratch + 512;
    }
    if (name == "strerror") {
        writeString(scratch + 64, 192, strerror(a), false, true);
        return scratch + 64;
    }
    if (name == "setlocale") {
        const auto locale = readA(b);
        if (b && !locale.empty() && locale != "C" && locale != "POSIX") return 0;
        at<char>(scratch, 256) = 'C';
        return scratch + 256;
    }
    // The default C locale has one decimal separator and no grouping or currency.
    memset(guest<void>(scratch + 264), 0, 56);
    at<char>(scratch, 320) = '.';
    for (unsigned i = 0; i < 10; ++i)
        at<x86b_gptr>(scratch + 264, i * 4) = scratch + (i ? 322 : 320);
    memset(guest<void>(scratch + 304), CHAR_MAX, 8);
    return scratch + 264;
}

uint32_t crtJump(x86b_thread *t, const Api &api) {
    const auto buffer = arg(t, 0), value = arg(t, 1);
    const auto teb = x86b_get_fs_base(t);
    x86b_cpu_context cpu{};
    x86b_get_context(t, &cpu);
    const auto stack = cpu.reg[X86B_ESP];
    constexpr x86b_reg saved[]{X86B_EBP, X86B_EBX, X86B_EDI, X86B_ESI, X86B_ESP};
    if (!buffer || !teb) return crtFail(t, EINVAL);
    if (std::string_view(api.name) == "_setjmp3") {
        memset(guest<void>(buffer), 0, 64);
        for (unsigned i = 0; i < std::size(saved); ++i) at<uint32_t>(buffer, i * 4) = cpu.reg[saved[i]];
        at<uint32_t>(buffer, 20) = at<uint32_t>(stack, 0);
        at<uint32_t>(buffer, 24) = at<uint32_t>(teb, 0);
        at<uint32_t>(buffer, 28) = Invalid;
        if (value) {
            at<uint32_t>(buffer, 36) = arg(t, 2);
            if (value > 1) at<uint32_t>(buffer, 28) = arg(t, 3);
            for (unsigned i = 2; i < std::min(value, 8U); ++i)
                at<uint32_t>(buffer, (8 + i) * 4) = arg(t, i + 2);
        }
        return 0;
    }
    const auto registration = at<uint32_t>(buffer, 24);
    if (registration != at<uint32_t>(teb, 0)) {
        // RtlUnwind removes any registration records between the current
        // frame and the saved setjmp frame before execution is restored.
        const auto kernel = x86bp_module("kernel32.dll");
        if (const auto unwind = x86bp_proc(kernel, "RtlUnwind", 0))
            call(unwind, X86B_STDCALL, X86B_RET_NONE, {registration == Invalid ? 0 : registration, 0, 0, 0});
    }
    if (const auto cleanup = at<uint32_t>(buffer, 36))
        call(cleanup, X86B_STDCALL, X86B_RET_NONE, {buffer});
    for (unsigned i = 0; i < std::size(saved); ++i) cpu.reg[saved[i]] = at<uint32_t>(buffer, i * 4);
    cpu.reg[X86B_ESP] += 4;
    cpu.reg[X86B_EAX] = value ? value : 1;
    cpu.eip = at<uint32_t>(buffer, 20);
    x86b_resume(t, &cpu);
    return 0;
}
