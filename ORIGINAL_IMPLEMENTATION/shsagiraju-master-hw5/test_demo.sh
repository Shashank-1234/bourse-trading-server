#!/bin/bash

# Wait for server to start (it should be started in background before running this)
echo "Waiting for server..."
sleep 2

# Define commands for Alice
# Login, deposit funds, check status, post buy order
(
echo "login alice"
sleep 1
echo "deposit 1000"
sleep 1
echo "status"
sleep 1
echo "buy 10 50"  # Buy 10 units at max price 50
sleep 2
) | hw5/util/client -p 3333 -q &

PID_ALICE=$!

# Define commands for Bob
# Login, escrow items, check status, post sell order that matches Alice
(
sleep 2
echo "login bob"
sleep 1
echo "escrow 20"
sleep 1
echo "status"
sleep 1
echo "sell 10 40" # Sell 10 units at min price 40. Should match Alice's buy at 50.
sleep 2
echo "status"
) | hw5/util/client -p 3333 -q &

PID_BOB=$!

wait $PID_ALICE
wait $PID_BOB

echo "Test sequence completed."
