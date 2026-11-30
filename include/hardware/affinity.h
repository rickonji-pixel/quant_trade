#pragma once

// #include <pthread.h>
// void pint_to_cpu(int cpu) {
//     cput_set_t set;
//     CPU_ZERO(&set);
//     CPU_SET(cpu, &set);
//     pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
// }