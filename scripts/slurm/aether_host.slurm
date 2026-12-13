#!/bin/bash
#SBATCH --job-name="aether_host"
#SBATCH --output="aether_host.out"
#SBATCH --error="aether_host.err"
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
# CLIENT_IP: the client job's node IP (see aether_client.out).
# Submit with: sbatch --export=ALL,CLIENT_IP=<ip> aether_host.slurm
srun ../../build/AetherClient --host "${CLIENT_IP:?set CLIENT_IP}" --frames 300
