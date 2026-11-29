//
// Created by justanhduc on 24/09/2022.
//

#ifndef LOCALTASKER_VERSION_H
#define LOCALTASKER_VERSION_H

#ifndef LT_VERSION
#define LT_VERSION 2.8.0
#endif

/* from https://github.com/LLNL/lbann/issues/117
 * and https://gcc.gnu.org/onlinedocs/cpp/Stringizing.html#Stringizing */
#define LT_MAKE_STR(x) _LT_MAKE_STR(x)
#define _LT_MAKE_STR(x) #x

#endif //LOCALTASKER_VERSION_H
