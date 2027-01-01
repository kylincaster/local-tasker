#!/bin/bash

REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO" || exit 1

# Some simple tasks
./local-tasker -K
./local-tasker ls
./local-tasker -n ls > /dev/null
./local-tasker -f ls
./local-tasker -nf ls > /dev/null
./local-tasker ls
./local-tasker cat
./local-tasker -w

LINES=`./local-tasker -l | grep finished | wc -l`
if [ $LINES -ne 5 ]; then
  echo "Error in simple tasks."
  exit 1
fi

./local-tasker -K

# Check errorlevel 1
./local-tasker -f ls
if [ $? -ne 0 ]; then
  echo "Error in errorlevel 1."
  exit 1
fi
# Check errorlevel 2
./local-tasker -f patata
if [ $? -eq 0 ]; then
  echo "Error in errorlevel 2."
  exit 1
fi
# Check errorlevel 3
./local-tasker patata
if [ $? -ne 0 ]; then
  echo "Error in errorlevel 3."
  exit 1
fi
# Check errorlevel 4
./local-tasker ls
./local-tasker -w
if [ $? -ne 0 ]; then
  echo "Error in errorlevel 4."
  exit 1
fi
# Check errorlevel 5
./local-tasker patata
./local-tasker -w
if [ $? -eq 0 ]; then
  echo "Error in errorlevel 5."
  exit 1
fi
./local-tasker -K

# Check urgency
./local-tasker sleep 1
./local-tasker ls
./local-tasker patata
./local-tasker -w
if [ $? -eq 0 ]; then
  echo "Error in urgency 1."
  exit 1
fi

./local-tasker sleep 1
./local-tasker ls
./local-tasker patata
./local-tasker -u
./local-tasker -w
if [ $? -ne 0 ]; then
  echo "Error in urgency 2."
  exit 1
fi

./local-tasker -K
./local-tasker sleep 1
./local-tasker ls
./local-tasker patata
./local-tasker -u 2
./local-tasker -w
if [ $? -ne 0 ]; then
  echo "Error in urgency 3."
  exit 1
fi

# Test remove job
./local-tasker -K
./local-tasker sleep 1 &&
./local-tasker ls 1 &&
./local-tasker ls 2 &&
./local-tasker -r 1 &&
./local-tasker -r &&
./local-tasker sleep 1 &&
./local-tasker -n ls > /dev/null &&
./local-tasker -n ls 2 > /dev/null &&
./local-tasker -r &&
./local-tasker -w
if [ $? -ne 0 ]; then
  echo "Error in remove job."
  exit 1
fi

./local-tasker -K

# Test not adding the job to finished.
./local-tasker ls
./local-tasker -w
LINES=`./local-tasker -l | grep finished | wc -l`
if [ $LINES -ne 1 ]; then
  echo "Error in not adding the job to finished."
  exit 1
fi

./local-tasker -nf ls > /dev/null
LINES=`./local-tasker -l | grep finished | wc -l`
if [ $LINES -ne 1 ]; then
  echo "Error in not adding the job to finished."
  exit 1
fi

./local-tasker -K

# Test clearing the finished jobs
./local-tasker ls
./local-tasker ls
./local-tasker ls
./local-tasker -nf ls > /dev/null
./local-tasker -C

LINES=`./local-tasker -l | wc -l`
if [ $LINES -ne 1 ]; then
  echo "Error clearing the finished jobs."
  exit 1
fi

./local-tasker -K

# Test clearing the finished jobs
# We start the daemon
./local-tasker > /dev/null
J1=`./local-tasker sleep 1`
J2=`./local-tasker sleep 2`
J3=`./local-tasker sleep 3`
./local-tasker -U $J2-$J3

if [ $? -ne 0 ]; then
  echo "Error clearing the finished jobs."
  exit 1
fi

./local-tasker -K
