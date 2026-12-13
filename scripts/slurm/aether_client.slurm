#!/bin/bash
#SBATCH --job-name="aether_client"
#SBATCH --output="aether_client.out"
#SBATCH --error="aether_client.err"
#SBATCH --partition=gpuA40x4
#SBATCH --mem=4G
#SBATCH --nodes=1
#SBATCH --ntasks-per-node=1
#SBATCH --cpus-per-task=1
#SBATCH --gpus-per-node=1
#SBATCH --gpu-bind=closest
#SBATCH --account=bche-delta-gpu
#SBATCH -t 00:01:00

module reset
module load cuda

echo -e "job $SLURM_JOBID is starting on `hostname`\n\n"
# Compute nodes have no display, so run headless. Start this job first, then
# pass this node's IP to the host job (printed below).
hostname -I
srun ../../build/AetherClient --client --headless --frames 300
