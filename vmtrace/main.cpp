#include <iostream>
#include <unistd.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <sys/errno.h>
#include <sys/user.h>
#include <getopt.h>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <algorithm>

struct ClockPage {
    unsigned long page_num;
    bool reference_bit;
};

struct LFUPage {
    unsigned long page_num;
    unsigned long frequency;
    unsigned long load_order;
};

bool fifo(std::vector<unsigned long>& memory,
          unsigned long page_num,
          int num_pages) {

    // Check if the page is in memory
    if (std::find(memory.begin(), memory.end(), page_num) != memory.end()) {
        return false;
    }

    // Page fault: add the page
    if (memory.size() < num_pages) {
        memory.push_back(page_num);
    }
    else {
        // Remove the oldest
        memory.erase(memory.begin());
        memory.push_back(page_num);
    }

    return true;
}

bool lru(std::vector<unsigned long>& memory,
         unsigned long page_num,
         int num_pages) {

    // Check if the page is already in mem
    auto it = std::find(memory.begin(), memory.end(), page_num);

    if (it != memory.end()) {
        // Move the recently used page to back
        memory.erase(it);
        memory.push_back(page_num);
        return false;
    }

    // Page fault: add page
    if (memory.size() < num_pages) {
        memory.push_back(page_num);
    }
    else {
        // Remove the least recently used 
        memory.erase(memory.begin());
        memory.push_back(page_num);
    }

    return true;
}

bool clock(std::vector<ClockPage>& memory,
           unsigned long page_num,
           int num_pages,
           int& clock_hand) {

    // Check if the page is already in memory
    for (auto& page : memory) {
        if (page.page_num == page_num) {
            page.reference_bit = true;
            return false;
        }
    }

    // Page fault: add the page if there is available space
    if (memory.size() < num_pages) {
        memory.push_back({page_num, true});
    }
    else {
        // Find a page with a reference bit of 0
        while (memory[clock_hand].reference_bit) {
            memory[clock_hand].reference_bit = false;
            clock_hand = (clock_hand + 1) % memory.size();
        }

        // Replace the page at the clock hand
        memory[clock_hand].page_num = page_num;
        memory[clock_hand].reference_bit = true;

        // Move the clock hand forward
        clock_hand = (clock_hand + 1) % memory.size();
    }

    return true;
}

bool lfu(std::vector<LFUPage>& memory,
         unsigned long page_num,
         int num_pages,
         unsigned long& next_order) {

    // Check if the page is already in mem
    for (auto& page : memory) {
        if (page.page_num == page_num) {
            page.frequency++;
            return false;
        }
    }

    // dd the page if there is available space
    if (memory.size() < num_pages) {
        memory.push_back({page_num, 1, next_order});
        next_order++;
    }
    else {
        // Find the least frequently used page
        auto it = std::min_element(memory.begin(), memory.end(),
            [](const LFUPage& a, const LFUPage& b) {
                if (a.frequency != b.frequency) {
                    return a.frequency < b.frequency;
                }

                return a.load_order < b.load_order;
            });

        *it = {page_num, 1, next_order};
        next_order++;
    }

    return true;
}

int main(int argc, char* argv[]) {
    long page_size = sysconf(_SC_PAGESIZE);
    const char *policy = "fifo";
    bool verbose = false;
    bool quiet = false;
    int num_pages = 10;

    int opt;

    while ((opt = getopt(argc, argv, "+p:n:vq")) != -1) {
        switch (opt) {
            case 'n':
                num_pages = atoi(optarg);
                break;

            case 'q':
                quiet = true;
                break;
            case 'p':
                policy = optarg;
                break;

            case 'v':
                verbose = true;
                break;

            default:
                std::cerr << "Usage: " << argv[0]
                            << " [-p fifo|lru|clock|lfu] [-n NNNN] [-v] [-q] command [arguments...]"
                            << std::endl;
                return 1;
        }
    }

    if (optind >= argc) {
        std::cerr << "Error: No command specified." << std::endl;
        return 1;
    }
    if (num_pages <= 0) {
        std::cerr << "Error: Number of pages must be greater than 0." << std::endl;
        return 1;
    }
    if (strcmp(policy, "fifo") != 0 &&
        strcmp(policy, "lru") != 0 &&
        strcmp(policy, "clock") != 0 &&
        strcmp(policy, "lfu") != 0) {
        std::cerr << "Invalid page replacement policy: "
                << policy << std::endl;
        return 1;
    }
    if (verbose && !quiet) {
        std::cout << "Page replacement policy: " << policy << std::endl;
        std::cout << "Number of pages: " << num_pages << std::endl;
        std::cout << "Command: " << argv[optind] << std::endl;
    }
    unsigned long memory_references = 0;
    unsigned long page_faults = 0;

    unsigned long current_page = 0;
    bool first_reference = true;

    std::vector<unsigned long> memory;
    std::vector<ClockPage> clock_memory;
    int clock_hand = 0;
    std::vector<LFUPage> lfu_memory;
    unsigned long next_order = 0;
    pid_t ch_pid = fork();
    if (ch_pid == -1) {
        perror("fork");
        return 1;
    }
    if (ch_pid == 0) {
        ptrace(static_cast<__ptrace_request>(PTRACE_TRACEME), getpid(), nullptr, nullptr);
        raise(SIGSTOP); 
        execvp(argv[optind], &argv[optind]);
        perror("execvp");
        return 1;
    } else {
        int status;
        user_regs_struct regs;
        // Wait for the child to stop before starting to trace its system calls
        waitpid(ch_pid, &status, 0);
        // Start tracing at the (first) system call of the child process
        ptrace((__ptrace_request) PTRACE_SINGLESTEP, ch_pid, nullptr, nullptr);

        while (true) {
            pid_t who = waitpid(ch_pid, &status, 0);

            if (who == -1) {
                perror("waitpid");
                break;
            }

            if (WIFEXITED(status) || WIFSIGNALED(status)) {
                break;
            }

            if (WIFSTOPPED(status)) {
                int signal = WSTOPSIG(status);

                if (signal != SIGTRAP) {
                    ptrace((__ptrace_request) PTRACE_SINGLESTEP,
                        ch_pid, nullptr, signal);
                    continue;
                }
            }

            // Get the CPU registers
            if (ptrace((__ptrace_request) PTRACE_GETREGS,
                    ch_pid, nullptr, &regs) == -1) {
                perror("PTRACE_GETREGS");
                break;
            }

            // Calculate the virtual page number
            unsigned long page_num = regs.rip / page_size;

            // Count this memory ref
            memory_references++;

            // Check for a page fault using selected policy
            bool page_fault = false;

            if (strcmp(policy, "fifo") == 0) {
                page_fault = fifo(memory, page_num, num_pages);
            }
            else if (strcmp(policy, "lru") == 0) {
                page_fault = lru(memory, page_num, num_pages);
            }
            else if (strcmp(policy, "clock") == 0) {
                page_fault = clock(clock_memory, page_num, num_pages, clock_hand);
            }
            else if (strcmp(policy, "lfu") == 0) {
                page_fault = lfu(lfu_memory, page_num, num_pages, next_order);
            }

            if (page_fault) {
                page_faults++;
            }

            // Print progress
            if (!quiet) {
                if (verbose) {
                    if (first_reference || page_num != current_page) {
                        std::cout << "[" << std::dec << memory_references
                                << "/" << page_faults << "] At: "
                                << std::hex << regs.rip
                                << " Page: " << page_num << '\n';
                    }
                    else {
                        std::cout << "[" << std::dec << memory_references
                                << "/" << page_faults << "] At: "
                                << std::hex << regs.rip << '\n';
                    }
                }
                else if (first_reference || page_num != current_page) {
                    std::cout << "[" << std::dec << memory_references
                            << "/" << page_faults << "] At: "
                            << std::hex << regs.rip
                            << " Page: " << page_num << '\n';
                }
            }

            // Update the current
            current_page = page_num;
            first_reference = false;

            // Continue tracing the next instr
            ptrace((__ptrace_request) PTRACE_SINGLESTEP,
                ch_pid, nullptr, nullptr);
        }

        std::cout << std::dec;

        std::cout << "Total memory references: "
                << memory_references << std::endl;

        std::cout << "Total page faults: "
                << page_faults << std::endl;
    }
    return 0;
}
