#!/bin/bash

# Some simple tasks
./localtasker -K
./localtasker ls
./localtasker -n ls > /dev/null
./localtasker -f ls
./localtasker -nf ls > /dev/null
./localtasker ls
./localtasker cat
./localtasker -w

LINES=`./localtasker -l | grep finished | wc -l`
if [ $LINES -ne 5 ]; then
  echo "Error in simple tasks."
  exit 1
fi

./localtasker -K

# Check errorlevel 1
./localtasker -f ls
if [ $? -ne 0 ]; then
  echo "Error in errorlevel 1."
  exit 1
fi
# Check errorlevel 2
./localtasker -f patata
if [ $? -eq 0 ]; then
  echo "Error in errorlevel 2."
  exit 1
fi
# Check errorlevel 3
./localtasker patata
if [ $? -ne 0 ]; then
  echo "Error in errorlevel 3."
  exit 1
fi
# Check errorlevel 4
./localtasker ls
./localtasker -w
if [ $? -ne 0 ]; then
  echo "Error in errorlevel 4."
  exit 1
fi
# Check errorlevel 5
./localtasker patata
./localtasker -w
if [ $? -eq 0 ]; then
  echo "Error in errorlevel 5."
  exit 1
fi
./localtasker -K

# Check urgency
./localtasker sleep 1
./localtasker ls
./localtasker patata
./localtasker -w
if [ $? -eq 0 ]; then
  echo "Error in urgency 1."
  exit 1
fi

./localtasker sleep 1
./localtasker ls
./localtasker patata
./localtasker -u
./localtasker -w
if [ $? -ne 0 ]; then
  echo "Error in urgency 2."
  exit 1
fi

./localtasker -K
./localtasker sleep 1
./localtasker ls
./localtasker patata
./localtasker -u 2
./localtasker -w
if [ $? -ne 0 ]; then
  echo "Error in urgency 3."
  exit 1
fi

# Test remove job
./localtasker -K
./localtasker sleep 1 &&
./localtasker ls 1 &&
./localtasker ls 2 &&
./localtasker -r 1 &&
./localtasker -r &&
./localtasker sleep 1 &&
./localtasker -n ls > /dev/null &&
./localtasker -n ls 2 > /dev/null &&
./localtasker -r &&
./localtasker -w
if [ $? -ne 0 ]; then
  echo "Error in remove job."
  exit 1
fi

./localtasker -K

# Test not adding the job to finished.
./localtasker ls
./localtasker -w
LINES=`./localtasker -l | grep finished | wc -l`
if [ $LINES -ne 1 ]; then
  echo "Error in not adding the job to finished."
  exit 1
fi

./localtasker -nf ls > /dev/null
LINES=`./localtasker -l | grep finished | wc -l`
if [ $LINES -ne 1 ]; then
  echo "Error in not adding the job to finished."
  exit 1
fi

./localtasker -K

# Test clearing the finished jobs
./localtasker ls
./localtasker ls
./localtasker ls
./localtasker -nf ls > /dev/null
./localtasker -C

LINES=`./localtasker -l | wc -l`
if [ $LINES -ne 1 ]; then
  echo "Error clearing the finished jobs."
  exit 1
fi

./localtasker -K

# Test clearing the finished jobs
# We start the daemon
./localtasker > /dev/null
J1=`./localtasker sleep 1`
J2=`./localtasker sleep 2`
J3=`./localtasker sleep 3`
./localtasker -U $J2-$J3

if [ $? -ne 0 ]; then
  echo "Error clearing the finished jobs."
  exit 1
fi

./localtasker -K
